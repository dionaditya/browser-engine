#include "css.h"
#include "dom.h"
#include "js.h"
#include "layout.h"

#include <memory>
#include "wasm.h"
#include "image.h"
#include "page.h"
#include "paint.h"
#include "server.h"
#include "selection.h"
#include "window.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <cstdlib>
#include <functional>
#include <vector>
#include <string>
#include <chrono>

using namespace nordwind;

namespace {

void count_text(const Box* b, int& lines, size_t& chars) {
    if (!b) return;
    for (const TextBox& tb : b->textboxes) {
        ++lines;
        chars += tb.text.size();
    }
    for (const Box* c : b->children) count_text(c, lines, chars);
}

}  // namespace

int main(int argc, char** argv) {
    // Whole-process wall clock for NW_DEBUG_TIME. Every printed phase starts
    // *after* this, so "total - sum(phases)" is the part of a load that no phase
    // line owns: document fetch, wasm boot, font enumeration, thread joins.
    const auto t_proc0 = std::chrono::steady_clock::now();
    auto proc_ms = [&] {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - t_proc0).count();
    };

    // `--run-wasm <file.wasm> [args...]`: execute a WASI module as a command.
    // This is the proof path for "another language inside wasm" -- whatever the
    // module was compiled from, the engine only sees `_start` and its output.
    if (argc >= 3 && std::string(argv[1]) == "--run-wasm") {
        if (std::getenv("NW_WASM_DEBUG")) nw_install_crash_handler();
        std::string err;
        auto inst = WasmInstance::load_file(argv[2], err);
        if (!inst) {
            std::fprintf(stderr, "nordwind: %s\n", err.c_str());
            return 1;
        }
        std::vector<std::string> wasm_argv{argv[2]};
        for (int i = 3; i < argc; ++i) wasm_argv.push_back(argv[i]);
        std::string out;
        if (!inst->instantiate(err)) {
            std::fprintf(stderr, "nordwind: %s\n", err.c_str());
            return 1;
        }
        const bool ok = inst->has_function("_start")
                            ? inst->run_wasi("_start", wasm_argv, "", out, err)
                            : inst->run_wasi("main", wasm_argv, "", out, err);
        std::fputs(out.c_str(), stdout);
        if (!ok) {
            std::fprintf(stderr, "nordwind: wasm: %s\n", err.c_str());
            return 1;
        }
        return 0;
    }

    // `--run-js <script.js> [engine.wasm]`: run JavaScript by feeding the source
    // to the QuickJS reactor module that is itself compiled to wasm. The engine
    // is the only thing touching the wasm runtime; the script never runs
    // natively.
    if (argc >= 3 && std::string(argv[1]) == "--run-js") {
        if (std::getenv("NW_WASM_DEBUG")) nw_install_crash_handler();
        const std::string engine = argc >= 4 ? argv[3] : "";
        std::string out;
        std::string err;
        const bool ok = nordwind::run_js_file(argv[2], engine, out, err);
        std::fputs(out.c_str(), stdout);
        if (!ok) {
            std::fprintf(stderr, "nordwind: js: %s\n", err.c_str());
            return 1;
        }
        return 0;
    }

    // `--measure <text>`: report HarfBuzz advances at a few sizes so wrapping can
    // be compared with a real browser's canvas measureText.
    if (argc >= 3 && std::string(argv[1]) == "--measure") {
        const std::string text = argv[2];
        const char* family = argc >= 4 ? argv[3] : "serif";
        const float size = argc >= 5 ? static_cast<float>(std::atof(argv[4])) : 16.0f;
        std::printf("%.2f (%s %.1fpx)\n", measure_text_width_family(text, size, false, family),
                    family, size);
        return 0;
    }

    std::string input = "samples/layout-rich.html";
    std::string out_png;
    int width = 800;
    bool dump_none = false;
    bool dump_boxes = false;
    bool dump_hidden = false;
    bool dump_style_hash = false;
    std::string click_at, hover_at;
    float scroll_y = 0;
    float page_time_ms = 16;   // one frame of page time by default
    std::string focus_sel, type_text, select_spec;
    std::vector<std::string> key_specs;
    std::vector<std::string> eval_specs;   // --eval: probe page state, prints what it logs
    int serve_port = 0;
    bool windowed = false;
    float zoom = 1.0f;   // device scale: layout at width/zoom, paint scaled
    int device = 1;      // backing scale: layout unchanged, paint at N device px


    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if ((a == "-o" || a == "--png") && i + 1 < argc) {
            out_png = argv[++i];
        } else if (a == "--css-dump-none") {
            dump_none = true;
        } else if (a == "--dump-boxes") {
            dump_boxes = true;
        } else if (a == "--dump-hidden") {
            dump_hidden = true;
        } else if (a == "--no-js") {
            setenv("NW_NO_JS", "1", 1);
        } else if (a == "--dump-dom") {
            setenv("NW_DUMP_DOM", "1", 1);
        } else if (a == "--dump-style-hash") {
            dump_style_hash = true;
        } else if ((a == "-w" || a == "--width") && i + 1 < argc) {
            width = std::atoi(argv[++i]);
        } else if (a == "--state" && i + 1 < argc) {
            // Fake interactive states for a screenshot: hover,focus,active.
            setenv("NW_STATE", argv[++i], 1);
        } else if (a == "--anim-time" && i + 1 < argc) {
            // Freeze CSS animations at N seconds (default 0 = first frame).
            setenv("NW_ANIM_TIME", argv[++i], 1);
        } else if (a == "--click" && i + 1 < argc) {
            // Dispatch a real click at viewport coordinates after layout.
            click_at = argv[++i];
        } else if (a == "--hover" && i + 1 < argc) {
            hover_at = argv[++i];
        } else if (a == "--scroll" && i + 1 < argc) {
            scroll_y = static_cast<float>(std::atoi(argv[++i]));
        } else if (a == "--time" && i + 1 < argc) {
            // Page time to run before the screenshot: rAF frames, timers and
            // animation sampling all follow this virtual clock (ms).
            page_time_ms = static_cast<float>(std::atof(argv[++i]));
        } else if (a == "--frames" && i + 1 < argc) {
            page_time_ms = 16.0f * static_cast<float>(std::atoi(argv[++i]));
        } else if (a == "--zoom" && i + 1 < argc) {
            // Browser-style zoom: the viewport stays `width` device px, the page
            // is laid out at width/zoom CSS px and painted through one CTM.
            zoom = static_cast<float>(std::atof(argv[++i]));
            if (zoom < 0.2f) zoom = 0.2f;
            if (zoom > 8.0f) zoom = 8.0f;
        } else if ((a == "--scale" || a == "--dsf") && i + 1 < argc) {
            // Backing scale, the way a Retina window paints: layout stays in CSS
            // px, the PNG comes out width*device. Reproduces Retina-only defects
            // (text metrics, pixel snapping) without a Mac.
            device = std::atoi(argv[++i]);
            if (device < 1) device = 1;
            if (device > 4) device = 4;
        } else if (a == "--serve" && i + 1 < argc) {
            // Live view: keep the page loaded, serve it over HTTP and accept the
            // viewer's input as synthetic events (the "real browser" mode).
            serve_port = std::atoi(argv[++i]);
        } else if (a == "--window") {
            // Native window (macOS only): a real NSWindow with native scrolling,
            // clicks, keyboard and text selection, driven by the same Session the
            // HTTP live view uses.
            windowed = true;
        } else if (a == "--select" && i + 1 < argc) {
            // x1,y1,x2,y2 in page pixels: drag from one point to the other.
            select_spec = argv[++i];
        } else if (a == "--focus" && i + 1 < argc) {
            // CSS selector for the element that receives typed/keyboard input.
            focus_sel = argv[++i];
        } else if (a == "--type" && i + 1 < argc) {
            type_text = argv[++i];
        } else if (a == "--eval" && i + 1 < argc) {
            eval_specs.push_back(argv[++i]);
        } else if ((a == "--key" || a == "--press") && i + 1 < argc) {
            // Named key, optionally with modifiers: Enter, Tab, Escape, ArrowDown,
            // ctrl+Enter. Repeatable; each fires keydown/keypress/keyup.
            key_specs.push_back(argv[++i]);
        } else if (a == "--dialogs" && i + 1 < argc) {
            // accept | dismiss: what alert/confirm/prompt answer.
            setenv("NW_DIALOGS", argv[++i], 1);
        } else if ((a == "--vh" || a == "--viewport-height") && i + 1 < argc) {
            // `vh` units need a real viewport height to resolve against; without
            // this a page laid out for a 1200px-tall window is measured against
            // the 720px default and every full-height hero comes out short.
            g_viewport_height = static_cast<float>(std::atoi(argv[++i]));
        } else if (!a.empty() && a[0] != '-') {
            input = a;
        }
    }

    if (windowed) {
        // The native window owns the page: no PNG, no HTTP. macOS only — the
        // symbol is compiled in by CMake when APPLE (src/macos_window.mm).
#ifdef NW_HAVE_COCOA
        ViewConfig cfg;
        cfg.url = input;
        cfg.width = width;
        cfg.height = static_cast<int>(g_viewport_height);
        return run_native_window(cfg);
#else
        std::fprintf(stderr,
                     "nordwind: --window needs the macOS build (./build-macos.sh).\n"
                     "          on this host use --serve PORT, or -o out.png\n");
        return 2;
#endif
    }

    if (serve_port > 0) {
        ViewConfig cfg;
        cfg.url = input;
        cfg.width = width;
        cfg.height = static_cast<int>(g_viewport_height);
        cfg.port = serve_port;
        return run_view_server(cfg);
    }

    const auto t_load0 = std::chrono::steady_clock::now();
    LoadedPage page = load_page(input);
    const auto t_load1 = std::chrono::steady_clock::now();
    const double fetch_ms =
        std::chrono::duration<double, std::milli>(t_load1 - t_load0).count();
    if (std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "phase: fetch %.0fms (%zu bytes)\n", fetch_ms, page.html.size());
    if (!page.error.empty()) {
        std::fprintf(stderr, "nordwind: %s\n", page.error.c_str());
        return 1;
    }
    // Fresh document: its stylesheets must be fetched, not served from the
    // previous page's cache.
    clear_css_cache();

    const auto t_parse0 = std::chrono::steady_clock::now();
    auto doc = parse_html(page.html);
    const double parse_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_parse0).count();
    if (std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "phase: html parse %.0fms (%zu bytes)\n", parse_ms, page.html.size());
    if (!doc) {
        std::fprintf(stderr, "nordwind: parse failed\n");
        return 1;
    }

    // The document's scroll offset lives on the document node, so sticky boxes,
    // the viewport scrollbar and window.scrollY all read the same number.
    doc->scroll_y = scroll_y;

    auto now_ms = [] {
        using namespace std::chrono;
        return static_cast<long long>(
            duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
    };
    const long long t_css0 = now_ms();
    const std::string css_text = collect_css(doc.get(), page.base_url);
    StyleSheet sheet = StyleSheet::parse(css_text);
    const long long t_css1 = now_ms();
    // Webfonts must be on disk before anything measures text.
    const auto t_font0 = std::chrono::steady_clock::now();
    load_font_faces(sheet.font_faces, page.base_url);
    const auto t_font1 = std::chrono::steady_clock::now();
    const double fonts_ms =
        std::chrono::duration<double, std::milli>(t_font1 - t_font0).count();
    if (std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "phase: fonts %.0fms\n", fonts_ms);

    if (dump_none) {
        for (const Rule& r : sheet.rules) {
            for (const Declaration& d : r.decls) {
                if (d.name == "display" && d.value == "none" && !r.selectors.empty()) {
                    std::printf("%s\n", r.selectors.front().text.c_str());
                }
            }
        }
        return 0;
    }
    // Styles are computed before scripts run: that is what a browser does
    // (render-blocking CSS) and what makes getComputedStyle and layout reads
    // meaningful while a script is still executing.
    auto sheet_ptr = std::make_shared<StyleSheet>(std::move(sheet));
    const auto t_cas0b = std::chrono::steady_clock::now();
    apply_cascade(doc.get(), *sheet_ptr);
    const auto t_cas1b = std::chrono::steady_clock::now();
    if (std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "phase: cascade %.0fms\n",
                     std::chrono::duration<double, std::milli>(t_cas1b - t_cas0b).count());

    // Layout in one place, with the viewport scrollbar handled the way a browser
    // does it: a document taller than the viewport reserves the classic 15px
    // gutter, so the page is laid out 1265 wide in a 1280 window (Chromium's own
    // layout viewport) and every centred band lands where Chromium puts it.
    // Reserving can only make the page taller, so one correction pass converges.
    bool doc_scrollbar = false;
    auto build_layout = [&](bool reserve) {
        float lw = static_cast<float>(width) / zoom;
        if (reserve) lw -= 15.0f;
        auto l = compute_layout(doc.get(), std::max(1.0f, lw), page.base_url);
        if (l) note_page_height(std::max(l->root ? l->root->height : 0.0f, l->content_height));
        return l;
    };
    auto relayout = [&](bool verbose) {
        const auto t0 = std::chrono::steady_clock::now();
        auto l = build_layout(doc_scrollbar);
        const auto t1 = std::chrono::steady_clock::now();
        if (!l || !l->root) return l;
        const bool needs = l->root->height > g_viewport_height + 0.5f;
        bool corrected = false;
        if (needs != doc_scrollbar) {
            doc_scrollbar = needs;
            l = build_layout(doc_scrollbar);
            corrected = true;
        }
        if (verbose && std::getenv("NW_DEBUG_TIME"))
            std::fprintf(stderr, "reflow-layout: pass1 %.0fms | correction %s %.0fms | height %.0f\n",
                         std::chrono::duration<double, std::milli>(t1 - t0).count(),
                         corrected ? "yes" : "no",
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count(),
                         l && l->root ? l->root->height : 0.0);
        return l;
    };
    auto relayout_plain = [&]() { return relayout(false); };

    // Re-run cascade + layout on demand: a script that mutates the DOM and then
    // reads offsetWidth/getBoundingClientRect gets real numbers back. Only the
    // subtrees the mutation natives recorded are re-cascaded; the hook falls
    // back to a document cascade when nothing was recorded.
    set_reflow_hook([&] {
        const auto t_ref0 = std::chrono::steady_clock::now();
        apply_cascade_incremental(doc.get(), *sheet_ptr);
        auto l = relayout(true);
        (void)l;
        // Attribute the seconds a geometry read costs: a script that mutates and
        // measures pays a cascade + full relayout per read, and that lands inside
        // the eval that asked, not in the layout phase.
        g_reflow_us += static_cast<long long>(
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t_ref0).count());
        ++g_reflow_count;
    });

    // No layout has been published yet: the first geometry read must build it.
    mark_layout_dirty();

    // Measured negative: fetching the parsed document's images *before* scripts
    // (NW_PREFETCH_EARLY) overlaps them with the JS phase but starves a 1-core
    // host — js phase went 6.0 s → 5.5–7.2 s across runs, eval 2.26 s → 2.5–3.2 s.
    // Left off by default; the post-script prefetch stays where it was.
    if (std::getenv("NW_PREFETCH_EARLY")) {
        const auto early = collect_image_urls(doc.get(), page.base_url);
        if (std::getenv("NW_DEBUG_TIME"))
            std::fprintf(stderr, "phase: prefetch-early %zu images\n", early.size());
        prefetch_images(early);
    }

    const auto t_js0b = std::chrono::steady_clock::now();
    const JsReport js = run_scripts(doc.get(), page.base_url);
    const double js_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_js0b).count();
    if (std::getenv("NW_DEBUG_TIME")) {
        std::fprintf(stderr, "phase: js %.0fms (network %.0fms in %lld requests, cumulative)\n", js_ms,
                     g_fetch_us / 1000.0, g_fetch_count);
    }
    if (js.available) {
        std::printf("nordwind: js %d/%d scripts ran (%d failed)%s%s\n", js.scripts_run,
                    js.scripts_seen, js.scripts_failed, js.first_error.empty() ? "" : ": ",
                    js.first_error.empty() ? "" : js.first_error.substr(0, 160).c_str());
    } else {
        std::printf("nordwind: js engine unavailable: %s\n", js.first_error.c_str());
    }

    // Scripts may have injected stylesheets (a <style> element or a <link>) and
    // always leave the DOM changed: re-collect CSS, cascade and lay out again.
    const long long t_cas0 = now_ms();
    const std::string recss = collect_css(doc.get(), page.base_url);
    if (const char* dump_css = std::getenv("NW_DUMP_CSS")) {
        std::ofstream out(dump_css, std::ios::binary);
        out.write(recss.data(), static_cast<std::streamsize>(recss.size()));
    }
    const long long t_recss = now_ms();
    // A load already cascaded once for the parsed document, and the script-time
    // reflow hook re-cascaded every mutation. Re-running a full document cascade
    // here costs another 400-700 ms even when the stylesheet did not change, so
    // only reparse/restyle when the collected CSS actually differs; otherwise
    // drain whatever mutations the hook has not seen yet.
    const bool css_changed = recss != css_text;
    if (css_changed) {
        *sheet_ptr = StyleSheet::parse(recss);
        load_font_faces(sheet_ptr->font_faces, page.base_url);
        apply_cascade(doc.get(), *sheet_ptr);
    } else {
        apply_cascade_incremental(doc.get(), *sheet_ptr);
    }
    const long long t_reparse = now_ms();
    const long long t_refonts = t_reparse;
    if (std::getenv("NW_DEBUG_TIME")) {
        const CssCacheCounters cc = css_cache_counters();
        std::fprintf(stderr,
                     "css-detail: recollect %.0fms | reparse %.0fms | fonts %.0fms | "
                     "css-cache %zu hit / %zu fetched (%.1f KB)\n",
                     (t_recss - t_cas0) / 1000.0, (t_reparse - t_recss) / 1000.0,
                     (t_refonts - t_reparse) / 1000.0, cc.hits, cc.fetches,
                     cc.bytes / 1024.0);
    }
    const long long t_cas1 = now_ms();
    const auto t_lay0 = std::chrono::steady_clock::now();
    // Images are the dominant layout cost on media-heavy pages (each one is a
    // synchronous fetch at layout time); pull them in parallel first.
    if (std::getenv("NW_NO_PREFETCH") == nullptr) {
        const auto urls = collect_image_urls(doc.get(), page.base_url);
        if (std::getenv("NW_DEBUG_TIME"))
            std::fprintf(stderr, "phase: prefetch %zu images\n", urls.size());
        prefetch_images(urls);
    }
    auto layout = relayout_plain();
    const auto t_lay0s = t_lay0;
    const auto t_lay1s = std::chrono::steady_clock::now();
    const double layout_ms =
        std::chrono::duration<double, std::milli>(t_lay1s - t_lay0s).count();
    if (std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "phase: layout %.0fms\n", layout_ms);
    const long long t_lay1 = now_ms();
    if (!layout || !layout->root) {
        std::fprintf(stderr, "nordwind: layout failed\n");
        return 1;
    }

    // --dump-style-hash: one line per element with a hash of its complete
    // computed style (declarations, custom properties, pseudo layers, inline
    // style). Two builds that produce the same lines are style-identical, and
    // the number of *distinct* hashes bounds what style sharing can save.
    if (dump_style_hash) {
        std::vector<const Node*> stack{doc.get()};
        while (!stack.empty()) {
            const Node* n = stack.back();
            stack.pop_back();
            for (const auto& c : n->children) stack.push_back(c.get());
            if (n->type != NodeType::Element) continue;
            std::uint64_t h = 1469598103934665603ull;
            auto mix = [&h](const std::string& s) {
                for (unsigned char ch : s) {
                    h ^= ch;
                    h *= 1099511628211ull;
                }
                h ^= 0x1f;
                h *= 1099511628211ull;
            };
            if (std::getenv("NW_DUMP_STYLES")) {
                for (const auto& kv : n->computed_style)
                    std::printf("STYLE %s.%s %s=%s\n", n->tag.c_str(),
                                n->get_attr("class").c_str(), kv.first.c_str(), kv.second.c_str());
            }
            {
                std::vector<std::pair<std::string, std::string>> cs(n->computed_style.begin(),
                                                                    n->computed_style.end());
                std::sort(cs.begin(), cs.end());
                for (const auto& kv : cs) { mix(kv.first); mix(kv.second); }
            }
            mix("--custom--");
            {
                std::vector<std::pair<std::string, std::string>> cps(n->custom_props.begin(),
                                                                     n->custom_props.end());
                std::sort(cps.begin(), cps.end());
                for (const auto& kv : cps) { mix(kv.first); mix(kv.second); }
            }
            for (const auto& pk : n->pseudo_styles) {
                mix("::");
                mix(pk.first);
                for (const auto& kv : pk.second) { mix(kv.first); mix(kv.second); }
            }
            mix(n->get_attr("style"));
            std::printf("STYLEHASH %016llx %s %s\n",
                        static_cast<unsigned long long>(h), n->tag.c_str(),
                        n->get_attr("class").c_str());
        }
    }

    // Shared by the pre-input dump and the post-input one below: the first shows
    // what the page built on load, the second what a click/typing changed (a
    // search dialog that stays on its skeleton is only visible in the latter).
    std::function<void(const Node*, int)> dump_dom_tree = [&](const Node* n, int depth) {
        if (n->type == NodeType::Element) {
            const auto it = n->computed_style.find("display");
            const std::string disp = it == n->computed_style.end() ? "-" : it->second;
            std::printf("DOM %*s%s.%s display=%s\n", depth * 2, "", n->tag.c_str(),
                        n->get_attr("class").c_str(), disp.c_str());
            ++depth;
        }
        for (const auto& c : n->children) dump_dom_tree(c.get(), depth);
    };
    if (std::getenv("NW_DUMP_DOM")) dump_dom_tree(doc.get(), 0);

    // ---- page time ----------------------------------------------------------
    // The browser contract this engine now runs: mutations invalidate layout,
    // effects land on microtasks, timers fire on the clock, requestAnimationFrame
    // once per frame. `pump` advances the shim's clock in 16 ms steps and
    // re-cascades + re-lays-out only when the DOM really changed, so a page that
    // builds itself from a MutationObserver callback or an animation frame paints
    // the result instead of the pre-script skeleton.
    float page_now = 0;
    auto pump = [&](float until_ms) {
        const bool dbg = std::getenv("NW_DEBUG_TIME") != nullptr;
        for (int pass = 0; pass < 256 && page_now < until_ms + 16.0f; ++pass) {
            if (!js_available()) break;
            page_now += 16.0f;
            const auto p0 = std::chrono::steady_clock::now();
            if (!js_frame(page_now)) break;
            const auto p1 = std::chrono::steady_clock::now();
            {
                const std::string secs = std::to_string(page_now / 1000.0f);
                setenv("NW_ANIM_TIME", secs.c_str(), 1);
            }
            double cas_ms = 0, lay_ms = 0;
            bool relaid = false;
            if (layout_dirty()) {
                clear_layout_dirty();
                const auto c0 = std::chrono::steady_clock::now();
                apply_cascade_incremental(doc.get(), *sheet_ptr);
                const auto c1 = std::chrono::steady_clock::now();
                auto l = relayout_plain();
                const auto c2 = std::chrono::steady_clock::now();
                cas_ms = std::chrono::duration<double, std::milli>(c1 - c0).count();
                lay_ms = std::chrono::duration<double, std::milli>(c2 - c1).count();
                relaid = true;
                if (l && l->root) layout = std::move(l);
            }
            if (dbg)
                std::fprintf(stderr, "pump-pass %d t=%.0fms js_frame %.0fms%s cascade %.0fms layout %.0fms\n",
                             pass, page_now,
                             std::chrono::duration<double, std::milli>(p1 - p0).count(),
                             relaid ? "" : " (no reflow)", cas_ms, lay_ms);
            if (page_now >= until_ms && !layout_dirty()) break;
        }
    };
    const auto t_pump0 = std::chrono::steady_clock::now();
    pump(page_time_ms);
    const auto t_pump1 = std::chrono::steady_clock::now();
    const double frame_ms =
        std::chrono::duration<double, std::milli>(t_pump1 - t_pump0).count();
    if (std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "phase: first-frame %.0fms\n", frame_ms);


    // ---- selection ---------------------------------------------------------
    if (!select_spec.empty()) {
        float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        if (std::sscanf(select_spec.c_str(), "%f,%f,%f,%f", &x1, &y1, &x2, &y2) == 4) {
            set_selection_points(x1, y1, x2, y2);
            publish_selection(doc.get(), *layout);
            // Give the page a frame to observe it (a script may read
            // getSelection() from a timer).
            pump(page_now + 16.0f);
            publish_selection(doc.get(), *layout);
            std::printf("nordwind: selection %zu chars\n", selection_text(*layout).size());
        } else {
            std::fprintf(stderr, "nordwind: --select wants x1,y1,x2,y2\n");
        }
    }


    // ---- input: hover / click -------------------------------------------
    auto parse_xy = [](const std::string& spec, float& px, float& py) {
        const size_t comma = spec.find(',');
        if (comma == std::string::npos) return false;
        px = static_cast<float>(std::atof(spec.substr(0, comma).c_str()));
        py = static_cast<float>(std::atof(spec.substr(comma + 1).c_str()));
        return true;
    };
    auto relayout_now = [&] {
        apply_cascade_incremental(doc.get(), *sheet_ptr);
        auto l = relayout_plain();
        if (l && l->root) layout = std::move(l);
    };

    float hx = 0, hy = 0;
    if (!hover_at.empty() && parse_xy(hover_at, hx, hy)) {
        const Box* hit = box_at_modal(layout->root, hx, hy, scroll_y);
        if (hit) {
            set_hover_node(hit->node);
            relayout_now();
            std::printf("nordwind: hover at %g,%g -> <%s>\n", hx, hy,
                        hit->node ? hit->node->tag.c_str() : "?");
        }
    }

    float cx = 0, cy = 0;
    if (!click_at.empty() && parse_xy(click_at, cx, cy)) {
        const Box* hit = box_at_modal(layout->root, cx, cy, scroll_y);
        Node* target = hit ? const_cast<Node*>(hit->node) : nullptr;
        if (target && js_available()) {
            set_hover_node(target);
            js_dispatch(target, "mousemove", cx, cy);
            // Whole gesture + activation behavior (link, checkbox, details).
            // Navigation is a host action: this CLI has no history stack, so a
            // link that would navigate is reported instead of followed.
            js_click(target, cx, cy);
            std::printf("nordwind: click at %g,%g -> <%s class=\"%s\">\n", cx, cy,
                        target->tag.c_str(), target->get_attr("class").c_str());
            const std::string nav = doc ? doc->get_attr("data-nw-nav") : std::string();
            if (!nav.empty())
                std::printf("nordwind: click would navigate to %s\n", nav.c_str());
            relayout_now();   // the handler may have mutated the DOM
            pump(page_now + 16.0f);   // effects land on microtasks/rAF after it
        } else {
            std::printf("nordwind: click at %g,%g hit no element\n", cx, cy);
        }
    }
    // ---- keyboard: focus, typing, named keys --------------------------------
    // These run after the pointer so a click can open a dialog and the keys then
    // go to whatever the page focused. Each step re-lays out what the page did.
    if (!focus_sel.empty() && js_available()) {
        if (js_focus_selector(focus_sel)) {
            std::printf("nordwind: focused %s\n", focus_sel.c_str());
        } else {
            std::fprintf(stderr, "nordwind: focus %s: no such element or JS error\n", focus_sel.c_str());
        }
        relayout_now();
    }
    auto key_parts = [](const std::string& spec, std::string& key, int& mods) {
        key = spec;
        mods = 0;
        struct Mod { const char* name; int bit; };
        static const Mod kMods[] = {{"shift", 1}, {"ctrl", 2}, {"alt", 4}, {"meta", 8}, {"cmd", 8}};
        for (;;) {
            const size_t plus = key.find('+');
            if (plus == std::string::npos || plus + 1 >= key.size()) break;
            const std::string head = key.substr(0, plus);
            int bit = 0;
            for (const Mod& m : kMods)
                if (head == m.name) bit = m.bit;
            if (!bit) break;
            mods |= bit;
            key = key.substr(plus + 1);
        }
    };
    if (!type_text.empty() && js_available()) {
        if (!js_type_text(type_text)) std::fprintf(stderr, "nordwind: typing failed\n");
        relayout_now();
        pump(page_now + 16.0f);
    }
    for (const std::string& code : eval_specs) {
        if (!js_available()) break;
        const std::string out = js_eval(code);
        std::printf("nordwind: eval %s\n", out.empty() ? "(no output)" : out.c_str());
        relayout_now();
        pump(page_now + 16.0f);
    }
    for (const std::string& spec : key_specs) {
        if (!js_available()) break;
        std::string key;
        int mods = 0;
        key_parts(spec, key, mods);
        if (!js_key(key, key, mods)) std::fprintf(stderr, "nordwind: key %s failed\n", spec.c_str());
        relayout_now();
        pump(page_now + 16.0f);
    }
    if (std::getenv("NW_JS_DEBUG")) {
        const std::string logs = js_logs();
        if (!logs.empty()) std::fprintf(stderr, "---- page logs ----\n%s\n", logs.c_str());
    }
    if (std::getenv("NW_DUMP_DOM_AFTER")) {
        std::printf("---- dom after input ----\n");
        dump_dom_tree(doc.get(), 0);
    }
    js_shutdown();

    if (dump_hidden) {
        std::function<size_t(const Node*)> chars = [&](const Node* n) -> size_t {
            size_t s = n->type == NodeType::Text ? n->text.size() : 0;
            for (const auto& c : n->children) s += chars(c.get());
            return s;
        };
        std::function<void(const Node*, int)> walk = [&](const Node* n, int depth) {
            if (n->type == NodeType::Element) {
                const std::string d = style_of(n).display;
                if (d == "none") {
                    std::string cls;
                    for (const auto& kv : n->attrs) {
                        if (kv.first == "class") cls = kv.second;
                    }
                    std::printf("%*s<%s class=\"%s\"> %zu chars\n", depth, "", n->tag.c_str(),
                                cls.c_str(), chars(n));
                    return;
                }
            }
            for (const auto& c : n->children) walk(c.get(), depth + 1);
        };
        walk(doc.get(), 0);
        return 0;
    }

    if (dump_boxes) {
        std::function<void(const Box*, int)> dump = [&](const Box* b, int depth) {
            std::string preview;
            for (const TextBox& tb : b->textboxes) {
                if (preview.size() > 40) break;
                preview += tb.text + " ";
            }
            const char* bg = b->background_image.empty() ? "" : b->background_image.c_str();
            std::string tagcol = (b->node && b->node->type == NodeType::Element) ? b->node->tag : std::string("-");
            if (b->node && b->node->type == NodeType::Element) {
                std::string cls = b->node->get_attr("class");
                if (!cls.empty()) tagcol += "." + cls.substr(0, 34);
            }
            std::printf("%*s%-6s %-28s d=%-11s z=%-4d sw=%-10s x=%.0f y=%.0f w=%.0f h=%.0f fs=%-6s c=%-28s texts=%zu children=%zu %s%.40s\n",
                        depth * 2,
                        "", b->kind == BoxKind::Text ? "text" : b->kind == BoxKind::Inline ? "inline"
                            : b->kind == BoxKind::Anonymous ? "anon" : "block",
                        tagcol.c_str(),
                        b->style.display.c_str(), b->z_index, b->style.width.c_str(),
                        b->x, b->y, b->width, b->height, b->style.font_size.c_str(), b->style.color.c_str(),
                        b->textboxes.size(), b->children.size(),
                        preview.c_str(), bg);
            if (!b->style.margin_bottom.empty() && b->style.margin_bottom != "0")
                std::printf("%*s   mb=%s mt=%s gap=%s/%s\n", depth * 2, "", b->style.margin_bottom.c_str(),
                            b->style.margin_top.c_str(), b->style.row_gap.c_str(), b->style.column_gap.c_str());
            if ((!b->style.margin_left.empty() && b->style.margin_left != "0") ||
                (!b->style.margin_right.empty() && b->style.margin_right != "0"))
                std::printf("%*s   ml=%s mr=%s (%.1f/%.1f px)\n", depth * 2, "",
                            b->style.margin_left.c_str(), b->style.margin_right.c_str(), b->margin_left,
                            b->margin_right);
            const bool any_pad = (!b->style.padding_top.empty() && b->style.padding_top != "0") ||
                                 (!b->style.padding_left.empty() && b->style.padding_left != "0") ||
                                 (!b->style.padding_right.empty() && b->style.padding_right != "0") ||
                                 (!b->style.padding_bottom.empty() && b->style.padding_bottom != "0");
            if (any_pad)
                std::printf("%*s   pad=t%s r%s b%s l%s\n", depth * 2, "", b->style.padding_top.c_str(),
                            b->style.padding_right.c_str(), b->style.padding_bottom.c_str(),
                            b->style.padding_left.c_str());
            if (!b->background.empty()) std::printf("%*s   bgcolor=%s\n", depth * 2, "", b->background.c_str());
            for (const Box* c : b->children) dump(c, depth + 1);
        };
        dump(layout->root, 0);
        return 0;
    }

    const int height = static_cast<int>(std::ceil(layout->root->height * zoom));
    int lines = 0;
    size_t chars = 0;
    count_text(layout->root, lines, chars);
    std::printf("nordwind: %s (%zu html bytes, %zu css bytes, %zu rules, %d text runs, %zu chars)"
                " -> %.0fx%.0f\n",
                input.c_str(), page.html.size(), css_text.size(), sheet_ptr->rules.size(), lines, chars,
                layout->root->width, layout->root->height);

    if (out_png.empty()) return 0;

    // Guard against pathological pages: cairo image surfaces are allocation-bound.
    const int max_height = 20000;
    const int paint_h = height > 0 ? std::min(height, max_height) : 1;

    const float paint_scroll = layout->root ? layout->root->scroll_y : scroll_y;
    bool paint_ok = true;
    const double paint_ms = [&] {
        const auto p0 = std::chrono::steady_clock::now();
        const bool ok = paint_to_png(*layout, out_png, width, paint_h, "#ffffff", paint_scroll, zoom, device);
        paint_ok = ok;
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count();
    }();
    if (!paint_ok) {
        std::fprintf(stderr, "nordwind: paint failed\n");
        return 1;
    }
    if (std::getenv("NW_DEBUG_TIME")) {
        const long long t_paint1 = now_ms(), t_paint0 = t_paint1 - static_cast<long long>(paint_ms);
        std::fprintf(stderr,
                     "time: parse+css %.0fms | cascade %.0fms | layout %.0fms | paint %.0fms\n",
                     (t_css1 - t_css0) / 1000.0, (t_cas1 - t_cas0) / 1000.0,
                     (t_lay1 - t_cas1) / 1000.0, (t_paint1 - t_paint0) / 1000.0);
    }
    std::printf("nordwind: wrote %s (%dx%d%s)\n", out_png.c_str(), width, paint_h,
                paint_h < height ? ", clipped" : "");
    if (std::getenv("NW_DEBUG_TIME")) {
        const double cssparse_ms = static_cast<double>(t_css1 - t_css0);
        const double cascade0_ms = static_cast<double>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t_cas1b - t_cas0b).count());
        const double cascade1_ms = static_cast<double>(t_cas1 - t_cas0);
        const double total = proc_ms();
        const double sum = fetch_ms + parse_ms + cssparse_ms + cascade0_ms + fonts_ms + js_ms +
                           cascade1_ms + layout_ms + frame_ms + paint_ms;
        std::fprintf(stderr,
                     "time-total: %.0fms | fetch %.0f | parse %.0f | cssparse %.0f | cascade0 %.0f | "
                     "fonts %.0f | js %.0f | cascade1 %.0f | layout %.0f | frame %.0f | paint %.0f | "
                     "unaccounted %.0f\n",
                     total, fetch_ms, parse_ms, cssparse_ms, cascade0_ms, fonts_ms, js_ms,
                     cascade1_ms, layout_ms, frame_ms, paint_ms, total - sum);
    }
    return 0;
}
