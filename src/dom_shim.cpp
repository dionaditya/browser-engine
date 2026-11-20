// Generated from the original inline shim: the page-facing DOM API the sandboxed
// QuickJS module evaluates before any page script. Kept in its own translation
// unit so the C++ in js_host.cpp stays readable.
namespace nordwind {

extern const char* const kDomShim;

const char* const kDomShim = R"NW_SHIM((function () {
  var el = function (sel) {
    return {
      _sel: sel,
      set textContent(v) { __nw_set_text(sel, String(v)); },
      get textContent() { return __nw_get_text(sel); },
      set innerHTML(v) { __nw_set_html(sel, String(v)); },
      set innerText(v) { __nw_set_text(sel, String(v)); },
      set className(v) { __nw_set_attr(sel, 'class', String(v)); },
      get className() { return __nw_get_attr(sel, 'class'); },
      setAttribute: function (k, v) { __nw_set_attr(sel, String(k), String(v)); },
      getAttribute: function (k) { return __nw_get_attr(sel, String(k)); },
      appendChild: function () { return null; },
      addEventListener: function () {},
      removeEventListener: function () {},
      style: {
        setProperty: function (k, v) { __nw_set_style(sel, String(k), String(v)); }
      }
    };
  };
  var cache = {};
  var doc = {
    getElementById: function (id) {
      return cache['#' + id] || (cache['#' + id] = el('#' + id));
    },
    querySelector: function (sel) {
      return cache[sel] || (cache[sel] = el(String(sel)));
    },
    querySelectorAll: function () { return []; },
    getElementsByTagName: function () { return []; },
    createElement: function (tag) {
      return el('__phantom_' + tag + '_' + Math.random().toString(36).slice(2));
    },
    createTextNode: function (t) { return { textContent: String(t) }; },
    addEventListener: function () {},
    write: function () {}
  };
  Object.defineProperty(doc, 'body', { get: function () { return el('body'); } });
  Object.defineProperty(doc, 'documentElement', { get: function () { return el('html'); } });
  Object.defineProperty(doc, 'readyState', { get: function () { return 'complete'; } });

  globalThis.document = doc;
  globalThis.window = globalThis;
  globalThis.self = globalThis;
  globalThis.navigator = { userAgent: 'nordwind/0.1', language: 'en-US', languages: ['en-US'] };

  var BASE = (typeof __nw_base_url === 'function' ? __nw_base_url() : '');
  function resolveURL(u) {
    var s = String(u);
    if (/^[a-z][a-z0-9+.-]*:/i.test(s)) return s;
    if (s.indexOf('//') === 0) return 'https:' + s;
    var m = BASE.match(/^[a-z]+:\/\/[^\/]+/i);
    var origin = m ? m[0] : '';
    if (s.charAt(0) === '/') return origin + s;
    var dir = BASE.replace(/[^\/]*$/, '');
    return dir + s;
  }
  function URL(u, b) {
    var href = resolveURL(u === undefined ? BASE : u);
    var m = href.match(/^([a-z][a-z0-9+.-]*:)\/\/([^\/?#]*)([^?#]*)(\?[^#]*)?(#.*)?$/i) || [];
    this.href = href;
    this.protocol = m[1] || '';
    this.host = m[2] || '';
    this.hostname = (m[2] || '').replace(/:\d+$/, '');
    this.port = ((m[2] || '').match(/:(\d+)$/) || [])[1] || '';
    this.pathname = m[3] || '/';
    this.search = m[4] || '';
    this.hash = m[5] || '';
    this.origin = m[1] && m[2] ? m[1] + '//' + m[2] : '';
    this.toString = function () { return this.href; };
  }
  URL.prototype.toString = function () { return this.href; };
  globalThis.URL = URL;
  globalThis.URLSearchParams = function (init) {
    var pairs = [];
    if (typeof init === 'string') {
      init.replace(/^\?/, '').split('&').forEach(function (kv) {
        if (!kv) return;
        var i = kv.indexOf('=');
        pairs.push([decodeURIComponent(i < 0 ? kv : kv.slice(0, i)),
                    decodeURIComponent(i < 0 ? '' : kv.slice(i + 1))]);
      });
    }
    this.get = function (k) {
      for (var i = 0; i < pairs.length; i++) if (pairs[i][0] === k) return pairs[i][1];
      return null;
    };
    this.has = function (k) { return this.get(k) !== null; };
    this.append = function (k, v) { pairs.push([String(k), String(v)]); };
    this.set = function (k, v) { for (var i = 0; i < pairs.length; i++) if (pairs[i][0] === k) { pairs[i][1] = String(v); return; } pairs.push([String(k), String(v)]); };
    this.toString = function () {
      return pairs.map(function (p) {
        return encodeURIComponent(p[0]) + '=' + encodeURIComponent(p[1]);
      }).join('&');
    };
  };
  globalThis.location = {
    href: BASE, protocol: (BASE.match(/^[a-z]+:/i) || [''])[0],
    host: (BASE.match(/^[a-z]+:\/\/([^\/]+)/i) || ['', ''])[1],
    pathname: BASE.replace(/^[a-z]+:\/\/[^\/]+/i, '') || '/',
    search: '', hash: '', origin: (BASE.match(/^[a-z]+:\/\/[^\/]+/i) || [''])[0],
    assign: function () {}, replace: function () {}, reload: function () {},
    toString: function () { return BASE; }
  };
  globalThis.performance = globalThis.performance || {
    now: function () { return Date.now(); },
    mark: function () {}, measure: function () {}
  };
  globalThis.matchMedia = function () {
    return { matches: false, addListener: function () {}, removeListener: function () {},
             addEventListener: function () {}, removeEventListener: function () {} };
  };
  globalThis.devicePixelRatio = 1;
  function NoopObserver() {
    this.observe = function () {}; this.unobserve = function () {};
    this.disconnect = function () {}; this.takeRecords = function () { return []; };
  }
  globalThis.MutationObserver = NoopObserver;
  globalThis.IntersectionObserver = NoopObserver;
  globalThis.ResizeObserver = NoopObserver;
  globalThis.requestIdleCallback = function (fn) { try { fn({ timeRemaining: function () { return 5; } }); } catch (e) {} return 0; };
  globalThis.cancelIdleCallback = function () {};
  globalThis.structuredClone = function (v) { return JSON.parse(JSON.stringify(v)); };
  globalThis.localStorage = { getItem: function () { return null; }, setItem: function () {},
                              removeItem: function () {}, clear: function () {} };
  globalThis.sessionStorage = globalThis.localStorage;
  var log = function () {
    __nw_log(Array.prototype.slice.call(arguments).map(function (a) {
      try { return typeof a === 'string' ? a : JSON.stringify(a); } catch (e) { return String(a); }
    }).join(' '));
  };
  globalThis.console = { log: log, info: log, warn: log, error: log, debug: log };
  globalThis.alert = function () {};
  globalThis.addEventListener = function () {};
  globalThis.removeEventListener = function () {};
  globalThis.setTimeout = function (fn) {
    if (typeof fn === 'function') { try { fn(); } catch (e) { __nw_log('timer: ' + e); } }
    return 0;
  };
  globalThis.setInterval = function () { return 0; };
  globalThis.clearTimeout = function () {};
  globalThis.clearInterval = function () {};
  globalThis.requestAnimationFrame = function (fn) { try { fn(0); } catch (e) {} return 0; };
  globalThis.fetch = function () {
    var p = { then: function () { return p; }, catch: function () { return p; } };
    return p;
  };
  globalThis.XMLHttpRequest = function () {
    this.open = function () {};
    this.send = function () {};
    this.setRequestHeader = function () {};
  };
})();)NW_SHIM";

}  // namespace nordwind
