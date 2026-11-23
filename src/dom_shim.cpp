// Generated from the original inline shim: the page-facing DOM API the sandboxed
// QuickJS module evaluates before any page script. Kept in its own translation
// unit so the C++ in js_host.cpp stays readable.
//
// Elements are thin wrappers around host-assigned integer handles (0 is the
// document), so every property read/write goes straight to the real node tree
// the renderer walks. Script insertion runs immediately: a synchronous model
// still satisfies webpack's `script.onload` chunk loader.
namespace nordwind {

extern const char* const kDomShim;

const char* const kDomShim = R"NW_SHIM((function () {
  'use strict';
  var DOC = 0;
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
  function kebab(s) {
    return String(s).replace(/[A-Z]/g, function (c) { return '-' + c.toLowerCase(); });
  }

  // ---- events -------------------------------------------------------------
  // Capture down the ancestor chain, then target, then bubble back up. React
  // and every modal library depend on target/currentTarget, preventDefault and
  // stopPropagation being real, so this is a proper propagation path rather
  // than a single-element dispatch.
  // Listeners are keyed by the *handle*, not by the wrapper object: every
  // `getElementById` call builds a fresh wrapper, so a WeakMap keyed on the
  // object lost every listener registered on a previous wrapper.
  var listenerMap = {};
  function listenerKey(el) {
    if (!el) return 'x';
    if (el === globalThis) return 'w';
    if (el.__h !== undefined) return String(el.__h);
    return 'd';
  }
  function addListener(el, type, fn, opts) {
    if (typeof fn !== 'function') return;
    var k = listenerKey(el);
    var map = listenerMap[k] || (listenerMap[k] = {});
    var capture = !!(opts === true || (opts && opts.capture));
    (map[type] || (map[type] = [])).push({ fn: fn, capture: capture });
  }
  function listenersFor(el, type) {
    var map = listenerMap[listenerKey(el)];
    return map ? map[type] : null;
  }
  function makeEvent(type, props) {
    var ev = {
      type: type, bubbles: true, cancelable: true, defaultPrevented: false,
      target: null, currentTarget: null, eventPhase: 0, timeStamp: 0,
      _stop: false, _immediate: false,
      preventDefault: function () { this.defaultPrevented = true; this.returnValue = false; },
      stopPropagation: function () { this._stop = true; },
      stopImmediatePropagation: function () { this._stop = true; this._immediate = true; }
    };
    if (props) for (var k in props) ev[k] = props[k];
    ev.returnValue = true;
    return ev;
  }
  function pathOf(el) {
    var path = [], n = el;
    while (n) {
      path.push(n);
      n = (n === globalThis.document || n === globalThis) ? null : n.parentNode;
    }
    // The document takes the bubble after <html>, and window after that —
    // React 18 delegates at its root container, but Bootstrap-style widgets
    // listen on `document`.
    if (path[path.length - 1] !== globalThis.document) path.push(globalThis.document);
    path.push(globalThis);
    return path;
  }
  // Inline handlers (`<button onclick="...">`) are attributes, not properties:
  // nothing in this shim turned them into functions, so every page that wires
  // its behaviour in markup had dead controls. Compile one lazily per element
  // and type, the way a browser compiles the attribute into its handler slot.
  var inlineCache = {};
  function inlineHandler(el, type) {
    var src = el.getAttribute ? el.getAttribute('on' + type) : null;
    if (!src) return null;
    var key = el.__h + ':' + type;
    var fn = inlineCache[key];
    if (fn === undefined) {
      try {
        fn = new Function('event', src);
      } catch (e) {
        __nw_log('inline ' + type + ': ' + e);
        fn = null;
      }
      inlineCache[key] = fn;
    }
    return fn;
  }
  function invoke(el, ev, capture) {
    if (!el) return;
    ev.currentTarget = el;
    ev.eventPhase = capture ? 1 : 2;
    var arr0 = listenersFor(el, ev.type);
    if (arr0) {
      var arr = arr0.slice();
      for (var i = 0; i < arr.length; i++) {
        if (!!arr[i].capture !== !!capture) continue;
        try { arr[i].fn.call(el, ev); } catch (e) { __nw_log('listener: ' + e); }
        if (ev._immediate) return;
      }
    }
    if (!capture) {
      var h = el['on' + ev.type];
      // An exception in a property handler (script.onload, img.onerror) used to
      // vanish: ResourceLoader's module loader advances its state machine from
      // script.onload, so a throw there left modules in 'loading'/'executing'
      // forever with nothing in the log.
      if (typeof h === 'function') { try { h.call(el, ev); } catch (e) { __nw_log('on' + ev.type + ': ' + e); } }
      else {
        var f = inlineHandler(el, ev.type);
        if (f) {
          try { f.call(el, ev); } catch (e) { __nw_log('inline ' + ev.type + ': ' + e); }
        }
      }
    }
  }
  function fire(el, type, props, noBubble) {
    var ev = makeEvent(type, props);
    ev.target = el;
    var path = pathOf(el);
    for (var i = path.length - 1; i > 0 && !ev._stop; i--) invoke(path[i], ev, true);
    if (!ev._stop) invoke(el, ev, false);
    if (!noBubble && ev.bubbles !== false) {
      for (var j = 1; j < path.length && !ev._stop; j++) invoke(path[j], ev, false);
    }
    return ev;
  }
  // Host entry point: `--click` / `--hover` dispatch at the hit-tested element.
  globalThis.__nw_dispatch = function (h, type, extra) {
    var el = makeElement(h);
    var props = { bubbles: true, cancelable: true, clientX: extra && extra.x, clientY: extra && extra.y,
                  button: 0, buttons: type === 'mousedown' ? 1 : 0 };
    return fire(el, type, props);
  };

  // ---- click: the whole gesture, the way a browser splits it ----------------
  // AppKit hands the host a mousedown/mouseup pair; the *browser* decides what a
  // press means. Both engines keep that in two halves: anything that must not be
  // cancelable happens before dispatch (focus moves to the nearest focusable
  // ancestor — Gecko's EventStateManager::PreHandleEvent), and the conditional
  // half runs after, only if the click was not canceled (Gecko's
  // PostHandleEvent / DOM's "activation behavior"). Blink does the same:
  // HTMLAnchorElementBase::DefaultEventHandler navigates from the click event,
  // HTMLInputElement's activation behavior toggles checkedness and fires
  // input + change.
  function closestFocusable(el) {
    var n = el;
    while (n) {
      var t = (__nw_tag(n.__h) || '').toLowerCase();
      if (t === 'input' || t === 'textarea' || t === 'select' || t === 'button') return n;
      if (n.getAttribute && n.getAttribute('contenteditable') === 'true') return n;
      if (n.getAttribute && n.getAttribute('tabindex') !== null) return n;
      n = n.parentElement;
    }
    return null;
  }
  function radiosNamed(el, name) {
    if (!name) return [];
    var all = document.getElementsByTagName('input'), out = [];
    for (var i = 0; i < all.length; i++) {
      if (all[i] && (all[i].getAttribute('type') || '').toLowerCase() === 'radio' &&
          all[i].getAttribute('name') === name) out.push(all[i]);
    }
    return out;
  }
  // The activation behavior of the element a click landed on. Returns true when
  // it did something the host has to honour (navigation).
  function activate(el) {
    var n = el;
    while (n) {
      var tag = (__nw_tag(n.__h) || '').toLowerCase();
      var ty = (n.getAttribute('type') || '').toLowerCase();
      if (tag === 'input' && (ty === 'checkbox' || ty === 'radio')) {
        if (ty === 'radio') {
          var name = n.getAttribute('name');
          var group = radiosNamed(n, name);
          for (var i = 0; i < group.length; i++) {
            if (group[i].__h === n.__h || !group[i].checked) continue;
            group[i].checked = false;
            fire(group[i], 'input', { bubbles: true, cancelable: false });
            fire(group[i], 'change', { bubbles: true, cancelable: false });
          }
          n.checked = true;
        } else {
          n.checked = !n.checked;
        }
        fire(n, 'input', { bubbles: true, cancelable: false });
        fire(n, 'change', { bubbles: true, cancelable: false });
        return false;
      }
      if (tag === 'summary') {
        var det = n.parentElement;
        if (det && (__nw_tag(det.__h) || '').toLowerCase() === 'details') {
          if (det.hasAttribute('open')) det.removeAttribute('open');
          else det.setAttribute('open', '');
          fire(det, 'toggle', { bubbles: false, cancelable: false });
        }
        return false;
      }
      if (tag === 'label') {
        // A label activates its labeled control (html.spec label activation).
        var ctl = null, id = n.getAttribute('for');
        if (id) ctl = document.getElementById(id);
        if (!ctl) {
          var inner = n.querySelectorAll('input,button,select,textarea');
          if (inner.length) ctl = inner[0];
        }
        if (ctl && ctl.__h !== n.__h) return activate(ctl);
        return false;
      }
      if (tag === 'a' && n.getAttribute('href') !== null) {
        var href = n.getAttribute('href') || '';
        // The engine has one document and no history: the guest cannot fetch a
        // page, so the target is published on the document and the host reloads
        // it (the same string channel getSelection() uses).
        if (href && href.charAt(0) !== '#') {
          if (href.slice(0, 11).toLowerCase() !== 'javascript:') {
            __nw_attr_set(DOC, 'data-nw-nav', href);
            return true;
          }
        }
        return false;
      }
      n = n.parentElement;
    }
    return false;
  }
  // One pointer click at page coordinates: move focus if the target is a field,
  // then mousedown → mouseup → click and the activation behavior. `button` 0 and
  // no modifiers is what Blink's IsLinkClickButton() accepts as a link click.
  globalThis.__nw_click = function (h, x, y) {
    var el = makeElement(h);
    if (!el) return 0;
    var f = closestFocusable(el);
    if (f) setFocus(f);
    var props = { bubbles: true, cancelable: true, clientX: x, clientY: y, button: 0, buttons: 1 };
    fire(el, 'mousedown', props);
    props.buttons = 0;
    fire(el, 'mouseup', props);
    var ev = fire(el, 'click', props);
    if (ev.defaultPrevented) return 1;
    activate(el);
    return 0;
  };

  // ---- keyboard ------------------------------------------------------------
  // Keys are dispatched at the focused element and have the same shape a page
  // expects from a real browser: key/code/keyCode/which, modifier flags, repeat,
  // preventDefault/stopPropagation. When nothing is focused the target is <body>.
  // Default actions (activate a button with Enter/Space, type into a field,
  // Tab between fields, Escape closes a modal) run after dispatch unless the
  // page called preventDefault().
  var focusedH = 0;
  var KEYCODE = { Enter: 13, Tab: 9, Escape: 27, Backspace: 8, ' ': 32, ArrowLeft: 37, ArrowUp: 38,
                  ArrowRight: 39, ArrowDown: 40, Delete: 46, Home: 36, End: 35 };
  function focusableList() {
    var out = [], all = document.querySelectorAll('input,textarea,button,select,a[href],[tabindex]');
    for (var i = 0; i < all.length; i++) {
      var el = all[i];
      if (!el) continue;
      var t = (el.getAttribute('type') || '').toLowerCase();
      if (t === 'hidden') continue;
      if (el.getAttribute('disabled') !== null) continue;
      var ti = el.getAttribute('tabindex');
      if (ti !== null && parseInt(ti, 10) < 0) continue;
      out.push(el);
    }
    return out;
  }
  function setFocus(el) {
    var next = el && el.__h ? el.__h : 0;
    if (next === focusedH) return;
    var prev = focusedH ? makeElement(focusedH) : null;
    focusedH = next;
    // Publish it for the painter: the caret belongs to whatever this function
    // made the keyboard target.
    try { if (typeof __nw_focus_mark === 'function') __nw_focus_mark(next); } catch (e) {}
    if (prev && prev.dispatchEvent) fire(prev, 'blur', { bubbles: false, cancelable: false });
    if (next) {
      // focusin bubbles (that is how delegated listeners see it), focus does not.
      fire(makeElement(next), 'focusin', { bubbles: true, cancelable: false });
      fire(makeElement(next), 'focus', { bubbles: false, cancelable: false });
    }
  }
  globalThis.__nw_focus = function (h) { setFocus(h ? makeElement(h) : null); return focusedH; };
  globalThis.__nw_active = function () { return focusedH; };

  function keyEvent(type, key, code, mods) {
    var kc = KEYCODE[key];
    if (kc === undefined && key && key.length === 1) kc = key.toUpperCase().charCodeAt(0);
    var ev = makeEvent(type, {
      key: key, code: code || '', keyCode: kc || 0, which: kc || 0, charCode: 0,
      shiftKey: !!(mods & 1), ctrlKey: !!(mods & 2), altKey: !!(mods & 4), metaKey: !!(mods & 8),
      repeat: false, location: 0,
      getModifierState: function (m) { return false; }
    });
    ev.bubbles = true;
    ev.cancelable = true;
    return ev;
  }

  // Insert a character into a text field the way typing does: value changes and
  // an `input` event fires (React's controlled inputs depend on that pair).
  function typeInto(el, ch) {
    if (!el) return false;
    var tag = (__nw_tag(el.__h) || '').toLowerCase();
    if (tag !== 'input' && tag !== 'textarea') return false;
    var ty = (el.getAttribute('type') || 'text').toLowerCase();
    if (ty === 'checkbox' || ty === 'radio' || ty === 'range' || ty === 'color' ||
        ty === 'file' || ty === 'submit' || ty === 'button') return false;
    var cur = el.getAttribute('value') === null ? '' : el.getAttribute('value');
    el.setAttribute('value', cur + ch);
    fire(el, 'input', { bubbles: true, cancelable: false, data: ch });
    return true;
  }

  function defaultKeyAction(target, key, ev) {
    if (!target || target.__h === undefined) return;
    var tag = (__nw_tag(target.__h) || '').toLowerCase();
    var role = (target.getAttribute('role') || '').toLowerCase();
    var activates = (tag === 'button' || (tag === 'input' && /^(submit|button|checkbox|radio)$/.test((target.getAttribute('type') || '').toLowerCase())) ||
                     (tag === 'a' && target.getAttribute('href') !== null) || role === 'button');
    if (key === 'Enter' || key === ' ' || key === 'Spacebar') {
      if (activates) { target.click(); return; }
      if (tag === 'input' || tag === 'textarea') {
        var form = target.closest ? target.closest('form') : null;
        if (form) fire(form, 'submit', { bubbles: true, cancelable: true });
      }
      return;
    }
    if (key === 'Escape') {
      var open = document.querySelectorAll('[data-nw-modal]');
      for (var i = 0; i < open.length; i++) { if (open[i] && open[i].close) open[i].close(); }
      return;
    }
    if (key === 'Tab') {
      var list = focusableList();
      if (!list.length) return;
      var idx = -1;
      for (var j = 0; j < list.length; j++) if (list[j].__h === focusedH) { idx = j; break; }
      var next = ev.shiftKey ? (idx <= 0 ? list.length - 1 : idx - 1) : (idx + 1) % list.length;
      setFocus(list[next]);
      return;
    }
    if ((tag === 'input' || tag === 'textarea') && key === 'Backspace') {
      var v = target.getAttribute('value') || '';
      if (v.length) {
        target.setAttribute('value', v.slice(0, -1));
        fire(target, 'input', { bubbles: true, cancelable: false });
      }
    }
  }

  // One keystroke: keydown → keypress (printable only) → default action →
  // keyup, each cancelable, exactly the order a page sees.
  globalThis.__nw_key = function (type, key, code, mods) {
    mods = mods || 0;
    var target = focusedH ? makeElement(focusedH) : document.body;
    if (!target) target = document.body;
    var evd = fire(target, 'keydown', keyEvent('keydown', key, code, mods));
    if (type === 'keydown') {
      if (!evd.defaultPrevented) {
        if (key && key.length === 1 && !(mods & 2) && !(mods & 8)) {
          var press = keyEvent('keypress', key, code, mods);
          press.charCode = key.charCodeAt(0);
          var evp = fire(target, 'keypress', press);
          if (!evp.defaultPrevented) typeInto(focusedH ? makeElement(focusedH) : null, key);
        } else if (key === 'Enter') {
          var press2 = keyEvent('keypress', key, code, mods);
          press2.charCode = 13;
          fire(target, 'keypress', press2);
        }
        defaultKeyAction(target, key, evd);
      }
      fire(target, 'keyup', keyEvent('keyup', key, code, mods));
    }
    return evd.defaultPrevented ? 0 : 1;
  };
  // Type a string: one keystroke per character, so handlers that count keydowns
  // (search boxes, React inputs) see the same sequence a user produces.
  globalThis.__nw_type = function (text) {
    var s = String(text);
    for (var i = 0; i < s.length; i++) globalThis.__nw_key('keydown', s.charAt(i), '', 0);
    return s.length;
  };

  // ---- time: virtual clock, due-time timers, animation frames --------------
  // A screenshot has no wall clock to wait on, so the engine owns time: the host
  // advances `clock` in 16 ms steps (`--time`, `--frames`) and JS sees that clock
  // through performance.now() and the rAF timestamp. Timers carry a due time and
  // fire in order; a repeating timer reschedules from the frame it ran in.
  var clock = 0;
  var timers = [];
  var timerSeq = 1;
  function schedule(fn, delay, repeat) {
    var id = timerSeq++;
    var d = (typeof delay === 'number' && isFinite(delay) && delay > 0) ? delay : 0;
    if (typeof fn === 'function') {
      timers.push({ id: id, fn: fn, args: [].slice.call(arguments, 3), repeat: !!repeat,
                    delay: d, due: clock + d });
    }
    return id;
  }
  globalThis.setTimeout = function (fn, delay) {
    return schedule.apply(null, [fn, delay, false].concat([].slice.call(arguments, 2)));
  };
  globalThis.setInterval = function (fn, delay) {
    return schedule.apply(null, [fn, delay || 16, true].concat([].slice.call(arguments, 2)));
  };
  globalThis.clearTimeout = function (id) {
    for (var i = 0; i < timers.length; i++) if (timers[i].id === id) { timers.splice(i, 1); return; }
  };
  globalThis.clearInterval = globalThis.clearTimeout;
  // Two rAF queues. During load the host flushes queued frame callbacks without
  // moving the clock (ResourceLoader inserts embedded module CSS from a rAF
  // callback). A callback registered *from inside* such a flush belongs to the
  // next real frame, not to the load flush — otherwise a self-rearming animation
  // would burn every frame of the page at t=0 while the loader drains.
  var rafLoadQueue = [];
  var rafFrameQueue = [];
  var inRafFlush = false;
  globalThis.requestAnimationFrame = function (fn) {
    var id = timerSeq++;
    if (typeof fn === 'function') (inRafFlush ? rafFrameQueue : rafLoadQueue).push({ id: id, fn: fn });
    return id;
  };
  globalThis.cancelAnimationFrame = function (id) {
    var qs = [rafLoadQueue, rafFrameQueue];
    for (var q = 0; q < qs.length; q++)
      for (var i = 0; i < qs[q].length; i++) if (qs[q][i].id === id) { qs[q].splice(i, 1); return; }
  };
  globalThis.queueMicrotask = function (fn) {
    if (typeof fn === 'function') microtasks.push(fn);
  };
  // TextEncoder/TextDecoder: QuickJS ships neither. wasm-bindgen glue (Pagefind's
  // search bundle, which is what "Could not load search bundle" was hiding)
  // constructs a TextDecoder at module init and dies with "TextDecoder is not
  // defined" before it ever fetches its .wasm — so one missing global killed a
  // whole component. UTF-8 both ways, plus latin1/win-1252 for completeness.
  if (typeof globalThis.TextEncoder === 'undefined') {
    globalThis.TextEncoder = function () { this.encoding = 'utf-8'; };
    globalThis.TextEncoder.prototype.encode = function (input) {
      var s = String(input === undefined ? '' : input);
      var out = [];
      for (var i = 0; i < s.length; i++) {
        var c = s.charCodeAt(i);
        if (c >= 0xd800 && c <= 0xdbff && i + 1 < s.length) {
          var d = s.charCodeAt(i + 1);
          if (d >= 0xdc00 && d <= 0xdfff) { c = 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00); i++; }
        }
        if (c < 0x80) out.push(c);
        else if (c < 0x800) out.push(0xc0 | (c >> 6), 0x80 | (c & 63));
        else if (c < 0x10000) out.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
        else out.push(0xf0 | (c >> 18), 0x80 | ((c >> 12) & 63), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
      }
      var u = new Uint8Array(out.length);
      for (var k = 0; k < out.length; k++) u[k] = out[k];
      return u;
    };
    globalThis.TextEncoder.prototype.encodeInto = function (input, dst) {
      var bytes = this.encode(input);
      var n = Math.min(bytes.length, dst.length);
      for (var i = 0; i < n; i++) dst[i] = bytes[i];
      return { read: String(input).length, written: n };
    };
  }
  if (typeof globalThis.TextDecoder === 'undefined') {
    globalThis.TextDecoder = function (label, opts) {
      var l = String(label || 'utf-8').toLowerCase();
      this.encoding = (l === 'latin1' || l === 'iso-8859-1' || l === 'ascii' ||
                       l === 'windows-1252' || l === 'us-ascii') ? 'windows-1252' : 'utf-8';
      this.fatal = !!(opts && opts.fatal);
      this.ignoreBOM = !!(opts && opts.ignoreBOM);
    };
    globalThis.TextDecoder.prototype.decode = function (input) {
      if (input === undefined || input === null) return '';
      var b = input;
      if (b instanceof ArrayBuffer) b = new Uint8Array(b);
      else if (b.buffer instanceof ArrayBuffer) b = new Uint8Array(b.buffer, b.byteOffset || 0, b.byteLength);
      var out = '';
      var chunk = [];
      var i = 0;
      if (this.encoding === 'windows-1252') {
        for (; i < b.length; i++) {
          chunk.push(String.fromCharCode(b[i]));
          if (chunk.length >= 4096) { out += chunk.join(''); chunk = []; }
        }
        return out + chunk.join('');
      }
      if (!this.ignoreBOM && b.length >= 3 && b[0] === 0xef && b[1] === 0xbb && b[2] === 0xbf) i = 3;
      while (i < b.length) {
        var c = b[i++], cp = -1, need = 0;
        if (c < 0x80) cp = c;
        else if ((c & 0xe0) === 0xc0) { need = 1; cp = c & 31; }
        else if ((c & 0xf0) === 0xe0) { need = 2; cp = c & 15; }
        else if ((c & 0xf8) === 0xf0) { need = 3; cp = c & 7; }
        if (need) {
          if (i + need > b.length) { cp = -1; i = b.length; }
          else {
            for (var k = 0; k < need; k++) {
              var cc = b[i++];
              if ((cc & 0xc0) !== 0x80) { cp = -1; break; }
              cp = (cp << 6) | (cc & 63);
            }
          }
        }
        if (cp < 0) { if (this.fatal) throw new TypeError('invalid UTF-8'); cp = 0xfffd; }
        if (cp > 0xffff) {
          cp -= 0x10000;
          chunk.push(String.fromCharCode(0xd800 + (cp >> 10), 0xdc00 + (cp & 1023)));
        } else chunk.push(String.fromCharCode(cp));
        if (chunk.length >= 4096) { out += chunk.join(''); chunk = []; }
      }
      return out + chunk.join('');
    };
  }
  var microtasks = [];
  function runMicrotasks() {
    for (var guard = 0; guard < 16 && microtasks.length; guard++) {
      var batch = microtasks; microtasks = [];
      for (var i = 0; i < batch.length; i++) {
        try { batch[i](); } catch (e) { __nw_log('microtask: ' + e); }
      }
      deliverMutations();
    }
  }
  function runDue(until) {
    for (var rounds = 0; rounds < 8; rounds++) {
      var due = [], rest = [];
      for (var i = 0; i < timers.length; i++) {
        if (timers[i].due <= until) due.push(timers[i]); else rest.push(timers[i]);
      }
      if (!due.length) { timers = rest; return; }
      due.sort(function (a, b) { return a.due - b.due || a.id - b.id; });
      timers = rest;
      for (var j = 0; j < due.length; j++) {
        var t = due[j];
        statTimers++;
        try { t.fn.apply(null, t.args); } catch (e) { __nw_log('timer: ' + e); }
        runMicrotasks();
        if (t.repeat) { t.due = clock + (t.delay || 16); timers.push(t); }
      }
      deliverMutations();
      if (timers.length > 8192) timers.length = 8192;
    }
  }
  // Called by the host after the script drain and after each input event: run
  // everything that is already queued (a browser would run 0 ms timers too).
  globalThis.__nw_run_timers = function () {
    runDue(Infinity);
    runMicrotasks();
    deliverMutations();
  };
  // One animation frame, driven by absolute page time: the host passes the ms it
  // wants the page to have reached, the clock jumps there, due timers fire in
  // order, then the frame's rAF callbacks run with that timestamp.
  globalThis.__nw_frame = function (until) {
    var target = Number(until);
    if (!isFinite(target) || target <= clock) target = clock + 16;
    clock = target;
    runDue(clock);
    var batch = rafFrameQueue.concat(rafLoadQueue);
    rafFrameQueue = [];
    rafLoadQueue = [];
    for (var i = 0; i < batch.length; i++) {
      statRaf++;
      try { batch[i].fn(clock); } catch (e) { __nw_log('rAF: ' + e); }
    }
    runMicrotasks();
    deliverMutations();
    return clock;
  };
  // Run queued rAF callbacks without moving the clock. The load drain needs
  // them (ResourceLoader buffers embedded module CSS and flushes it from a
  // frame callback), but advancing page time before the first paint would shift
  // the page's animation clock and every later frame timestamp.
  globalThis.__nw_flush_raf = function () {
    var batch = rafLoadQueue;
    rafLoadQueue = [];
    inRafFlush = true;
    for (var i = 0; i < batch.length; i++) {
      try { batch[i].fn(clock); } catch (e) { __nw_log('rAF: ' + e); }
    }
    inRafFlush = false;
    runMicrotasks();
    deliverMutations();
  };
  globalThis.__nw_clock = function () { return clock; };
  // How much work the page has queued. The host uses it to skip frames on an
  // idle page instead of re-laying-out a static document forever.
  globalThis.__nw_pending = function () {
    return timers.length + rafLoadQueue.length + rafFrameQueue.length + microtasks.length + moQueue.length;
  };
  globalThis.__nw_run_microtasks = function () { runMicrotasks(); deliverMutations(); };
  // Work counters for the host's per-frame attribution: how many timers and rAF
  // callbacks one frame actually ran. A frame that costs seconds with two timers
  // due is one big callback, not a timer storm — different fix.
  var statTimers = 0, statRaf = 0, statMicro = 0;
  globalThis.__nw_stats = function () {
    return 'timers=' + statTimers + ' raf=' + statRaf + ' micro=' + statMicro +
           ' pending=' + globalThis.__nw_pending();
  };
  globalThis.__nw_stats_reset = function () { statTimers = 0; statRaf = 0; statMicro = 0; };

  // ---- promises/fetch -----------------------------------------------------
  function resolved(value) {
    var p = { _v: value, then: function (ok) { try { var r = ok ? ok(value) : value; return r && r.then ? r : resolved(r); } catch (e) { return rejected(e); } },
              catch: function () { return p; }, finally: function (f) { try { f(); } catch (e) {} return p; } };
    return p;
  }
  function rejected(err) {
    var p = { then: function (ok, bad) { try { return bad ? resolved(bad(err)) : p; } catch (e) { return p; } },
              catch: function (bad) { try { bad(err); } catch (e) {} return p; }, finally: function () { return p; } };
    return p;
  }
  function makeResponse(text, status, url) {
    return { ok: status >= 200 && status < 300, status: status, url: url || '',
             text: function () { return resolved(text); },
             // Bytes, for pages that fetch a .wasm or an image blob: the body is
             // refetched into a host blob and pulled out a byte at a time (the
             // string channel cannot carry arbitrary bytes).
             arrayBuffer: function () {
               if (!url) return resolved(new RealUint8(0));
               var id = __nw_fetch_blob(url);
               if (id < 0) return resolved(new RealUint8(0));
               var n = __nw_blob_len(id);
               var out = new RealUint8(n);
               for (var i = 0; i < n; i++) out[i] = __nw_blob_u8(id, i);
               return resolved(out);
             },
             bytes: function () { return this.arrayBuffer(); },
             json: function () { try { return resolved(JSON.parse(text)); } catch (e) { return rejected(e); } },
             headers: { get: function () { return null; }, has: function () { return false; } },
             clone: function () { return makeResponse(text, status); } };
  }
  globalThis.fetch = function (input, init) {
    var url = resolveURL(typeof input === 'string' ? input : input.url);
    try {
      var body = __nw_fetch(url);
      if (body === '' && init && init.method && init.method !== 'GET') return resolved(makeResponse('', 200));
      return resolved(makeResponse(body === null ? '' : body, body === '' ? 404 : 200, resolveURL(input)));
    } catch (e) { return rejected(e); }
  };
  globalThis.Headers = function () { this.get = function () { return null; }; };
  globalThis.Request = function (u, i) { this.url = resolveURL(u); this.init = i || {}; };
  globalThis.Response = function (t, o) { return makeResponse(t, (o && o.status) || 200); };
  // AbortSignal is a real global in every browser Google's bundles target:
  // `AbortSignal.timeout(ms)` is used for fetch/visibility races, and the
  // missing global aborted the whole module graph (the page then rendered as a
  // half-built skeleton). Keep the object shape close enough for the common
  // checks: `.aborted`, `.reason`, addEventListener('abort'), throwIfAborted().
  function makeAbortSignal() {
    var s = Object.create(globalThis.AbortSignal.prototype);
    s.aborted = false;
    s.reason = undefined;
    s.onabort = null;
    s._abort_listeners = [];
    return s;
  }
  function fireAbort(s) {
    var ev = { type: 'abort', target: s };
    try { if (typeof s.onabort === 'function') s.onabort(ev); } catch (e) {}
    var ls = s._abort_listeners || [];
    for (var i = 0; i < ls.length; i++) {
      try { ls[i].call(s, ev); } catch (e) {}
    }
  }
  globalThis.AbortSignal = function () { return makeAbortSignal(); };
  globalThis.AbortSignal.prototype.addEventListener = function (t, fn) {
    if (t === 'abort' && typeof fn === 'function') this._abort_listeners.push(fn);
  };
  globalThis.AbortSignal.prototype.removeEventListener = function (t, fn) {
    if (t !== 'abort') return;
    var ls = this._abort_listeners, out = [];
    for (var i = 0; i < ls.length; i++) if (ls[i] !== fn) out.push(ls[i]);
    this._abort_listeners = out;
  };
  globalThis.AbortSignal.prototype.dispatchEvent = function (ev) { fireAbort(this); return true; };
  globalThis.AbortSignal.prototype.throwIfAborted = function () {
    if (this.aborted) throw this.reason || { name: 'AbortError', message: 'signal is aborted' };
  };
  globalThis.AbortSignal.abort = function (reason) {
    var s = makeAbortSignal();
    s.aborted = true;
    s.reason = reason;
    return s;
  };
  globalThis.AbortSignal.timeout = function (ms) {
    var s = makeAbortSignal();
    setTimeout(function () {
      if (s.aborted) return;
      s.aborted = true;
      s.reason = { name: 'TimeoutError', message: 'signal timed out' };
      fireAbort(s);
    }, ms | 0);
    return s;
  };
  globalThis.AbortSignal.any = function (list) {
    var s = makeAbortSignal();
    for (var i = 0; i < (list || []).length; i++) {
      (function (src) {
        if (src.aborted) { s.aborted = true; s.reason = src.reason; return; }
        src.addEventListener('abort', function () {
          if (s.aborted) return;
          s.aborted = true;
          s.reason = src.reason;
          fireAbort(s);
        });
      })(list[i]);
    }
    return s;
  };
  globalThis.AbortController = function () {
    var s = makeAbortSignal();
    this.signal = s;
    this.abort = function (reason) {
      if (s.aborted) return;
      s.aborted = true;
      s.reason = reason === undefined ? { name: 'AbortError', message: 'aborted' } : reason;
      fireAbort(s);
    };
  };

  // ---- elements -----------------------------------------------------------
  // One prototype for every element; each object carries only its handle.
  var ElementProto = {};
  // One wrapper object per node handle. React (and every framework that keeps
  // state on the node) stores expandos on the element object; handing out a
  // fresh wrapper per access lost them, so `target.__reactFiber$…` was
  // undefined during event dispatch and nothing re-rendered.
  var wrapperCache = {};
  // Custom-element upgrades. A site's own elements (`<bd-search-results>`) do
  // their work in connectedCallback: the search dialog's "Start typing to
  // search…" placeholder is inserted there, so recording the definition without
  // ever upgrading an element left the panel empty — the dialog opened onto a
  // blank body. Upgrade lazily on wrapper creation (covers document parsing and
  // innerHTML) and eagerly from define().
  function upgradeElement(el) {
    if (!el || !el.__h || el.__upgraded) return el;
    var tag = '';
    try { tag = __nw_tag(el.__h); } catch (e) { return el; }
    var C = globalThis.customElements ? customElements.__defs[tag] : undefined;
    if (typeof C !== 'function') return el;
    el.__upgraded = true;
    var h = el.__h;
    try { if (C.prototype && C.prototype !== Object.getPrototypeOf(el)) Object.setPrototypeOf(el, C.prototype); } catch (e) {}
    try {
      var inst = new C();
      var keys = Object.getOwnPropertyNames(inst);
      for (var i = 0; i < keys.length; i++) {
        var k = keys[i];
        if (k === '__h') continue;
        el[k] = inst[k];
      }
    } catch (e) { /* a constructor that throws must not lose the element */ }
    el.__h = h;
    try { if (typeof el.connectedCallback === 'function') el.connectedCallback(); } catch (e) {}
    return el;
  }
  function upgradeSubtree(el) {
    if (!el || !el.__h) return;
    upgradeElement(el);
    try {
      var kids = el.getElementsByTagName ? el.getElementsByTagName('*') : [];
      for (var i = 0; i < kids.length; i++) upgradeElement(kids[i]);
    } catch (e) {}
  }
  function makeElement(h) {
    if (h === null || h === undefined) return null;
    // Handle 0 means "no node" — the natives return it for a miss. It used to
    // fall through to the document wrapper, so getElementById(nonexistent)
    // returned a truthy object: Pagefind's unique-id generator loops
    // `do { id += rand() } while (getElementById(id))` and spun forever.
    if (!h) return null;
    var tag = '';
    try { tag = __nw_tag(h); } catch (e) { return null; }
    if (!tag || tag === '#document') return document;
    // A document fragment is a child-only container, not the document: it needs
    // an element-shaped wrapper (appendChild/childNodes) with nodeType 11.
    if (tag === '#fragment') {
      var frag = Object.create(ElementProto);
      frag.__h = h;
      Object.defineProperty(frag, 'nodeType', { value: 11 });
      Object.defineProperty(frag, 'nodeName', { value: '#document-fragment' });
      wrapperCache[h] = frag;
      return frag;
    }
    var cached = wrapperCache[h];
    if (cached) return cached;
    var el = Object.create(ElementProto);
    el.__h = h;
    wrapperCache[h] = el;
    return upgradeElement(el);
  }

  function classList(el) {
    function parts() { return (el.getAttribute('class') || '').split(/\s+/).filter(Boolean); }
    function write(list) { el.setAttribute('class', list.join(' ')); }
    var list = {
      add: function () { var l = parts(); for (var i = 0; i < arguments.length; i++) if (l.indexOf(arguments[i]) < 0) l.push(arguments[i]); write(l); },
      remove: function () { var l = parts(); for (var i = 0; i < arguments.length; i++) { var k = l.indexOf(arguments[i]); if (k >= 0) l.splice(k, 1); } write(l); },
      contains: function (c) { return parts().indexOf(c) >= 0; },
      toggle: function (c, force) {
        var has = parts().indexOf(c) >= 0;
        var on = force === undefined ? !has : !!force;
        if (on && !has) this.add(c); else if (!on && has) this.remove(c);
        return on;
      },
      replace: function (a, b) { var l = parts(); var k = l.indexOf(a); if (k < 0) return false; l[k] = b; write(l); return true; },
      item: function (i) { return parts()[i] || null; },
      get length() { return parts().length; },
      get value() { return el.getAttribute('class') || ''; },
      forEach: function (fn, thisArg) { parts().forEach(fn, thisArg); },
      entries: function () { return parts().entries(); },
      keys: function () { return parts().keys(); },
      values: function () { return parts().values(); },
      toString: function () { return el.getAttribute('class') || ''; }
    };
    // A DOMTokenList is array-like and iterable. Vector's clientPreferences
    // reads the active preferences with
    // `Array.from(document.documentElement.classList).filter(...)`; a plain
    // object with methods made Array.from() return [] there, so every client
    // preference was treated as inactive and the Appearance panel was built
    // with no controls at all.
    Object.defineProperty(list, Symbol.iterator, {
      value: function () { return parts()[Symbol.iterator](); }, configurable: true, writable: true
    });
    return new Proxy(list, {
      get: function (t, k) {
        if (typeof k === 'string' && /^\d+$/.test(k)) return parts()[Number(k)];
        return t[k];
      },
      has: function (t, k) {
        if (typeof k === 'string' && /^\d+$/.test(k)) return Number(k) < parts().length;
        return k in t;
      }
    });
  }

  function styleProxy(el) {
    var store = {};
    var h = el && el.__h !== undefined ? el.__h : DOC;
    function noteStyle(p) {
      // A style write is an attribute mutation on the element (that is what an
      // observer reports), so frameworks that watch `style` see it.
      if (el && el.__h !== undefined) {
        recordMutation(el, { type: 'attributes', attributeName: 'style',
                             attributeNamespace: null, oldValue: null });
      }
    }
    return new Proxy(store, {
      get: function (t, k) {
        if (k === 'setProperty') return function (p, v) { __nw_style_set(h, String(p), String(v)); store[kebab(p)] = String(v); noteStyle(); };
        if (k === 'getPropertyValue') return function (p) { return __nw_style_get(h, String(p)) || store[kebab(p)] || ''; };
        if (k === 'removeProperty') return function (p) { __nw_style_set(h, String(p), ''); delete store[kebab(p)]; noteStyle(); };
        if (k === 'cssText') return '';
        if (typeof k !== 'string') return undefined;
        var v = __nw_style_get(h, kebab(k));
        return v || store[kebab(k)] || '';
      },
      set: function (t, k, v) {
        if (typeof k !== 'string') return true;
        if (k === 'cssText') return true;
        __nw_style_set(h, kebab(k), String(v));
        store[kebab(k)] = String(v);
        noteStyle();
        return true;
      },
      has: function () { return true; }
    });
  }

  function datasetProxy(el) {
    return new Proxy({}, {
      get: function (t, k) {
        if (typeof k !== 'string' || k === 'toString') return undefined;
        var v = __nw_attr(el.__h, 'data-' + kebab(k));
        return __nw_has_attr(el.__h, 'data-' + kebab(k)) ? v : undefined;
      },
      set: function (t, k, v) { __nw_attr_set(el.__h, 'data-' + kebab(k), String(v)); return true; },
      has: function (t, k) { return !!__nw_has_attr(el.__h, 'data-' + kebab(k)); }
    });
  }

  // x,y,width,height of the last layout pass ("__nw_rect" is served by the host
  // through the style native, so the wasm guest needs no extra import).
  function nwRect(h) {
    if (h === undefined || h === null) return [0, 0, 0, 0];
    var s = __nw_style_get(h, '__nw_rect') || '';
    var p = s.split(',');
    function f(v) { var n = parseFloat(v); return isFinite(n) ? n : 0; }
    return [f(p[0]), f(p[1]), f(p[2]), f(p[3])];
  }

  // scrollTop, scrollHeight, clientWidth, clientHeight from the last layout.
  function nwScroll(h) {
    if (h === undefined || h === null) return [0, 0, 0, 0];
    var s = __nw_style_get(h, '__nw_scroll') || '';
    var p = s.split(',');
    function f(v) { var n = parseFloat(v); return isFinite(n) ? n : 0; }
    return [f(p[0]), f(p[1]), f(p[2]), f(p[3])];
  }

  // childNodes covers every node type; `children` stays element-only. The
  // natives hand out a handle per child, and makeNode() decides which wrapper
  // (element or text) to build, so jQuery's fragment building keeps its text.
  function nodesOf(el) {
    var n = __nw_node_count(el.__h), out = [];
    for (var i = 0; i < n; i++) {
      var c = makeNode(__nw_node_at(el.__h, i));
      if (c) out.push(c);
    }
    out.item = function (i) { return this[i] || null; };
    return out;
  }

  function makeText(h) {
    if (!h) return null;
    var w = {
      __h: h, __text: true, nodeType: 3, nodeName: '#text',
      get textContent() { return __nw_text(h); },
      set textContent(v) { __nw_text_set(h, String(v)); },
      get nodeValue() { return __nw_text(h); },
      set nodeValue(v) { __nw_text_set(h, String(v)); },
      get data() { return __nw_text(h); },
      set data(v) { __nw_text_set(h, String(v)); },
      get length() { return __nw_text(h).length; },
      get parentNode() { return makeNode(__nw_parent(h)); },
      get parentElement() { return makeNode(__nw_parent(h)); },
      get childNodes() { return []; },
      get firstChild() { return null; },
      get lastChild() { return null; },
      get nextSibling() { return null; },
      cloneNode: function () { return makeText(__nw_clone(h, 1)); },
      remove: function () { __nw_remove(h); },
      toString: function () { return __nw_text(h); }
    };
    return w;
  }

  function makeNode(h) {
    if (!h) return null;
    var t = __nw_node_type(h);
    if (t === 3 || t === 8) return makeText(h);
    return makeElement(h);
  }

  function childrenOf(el) {
    var n = __nw_child_count(el.__h), out = [];
    for (var i = 0; i < n; i++) {
      var e = makeElement(__nw_child(el.__h, i));
      if (e) out.push(e);
    }
    return out;
  }

  var shared = {
    get ownerDocument() { return document; },
    get nodeType() { return 1; },
    get nodeName() { return (__nw_tag(this.__h) || '').toUpperCase(); },
    get tagName() { return (__nw_tag(this.__h) || '').toUpperCase(); },
    get localName() { return __nw_tag(this.__h); },
    get id() { return this.getAttribute('id') || ''; },
    set id(v) { this.setAttribute('id', v); },
    get className() { return this.getAttribute('class') || ''; },
    set className(v) { this.setAttribute('class', v); },
    get classList() { return classList(this); },
    get dataset() { return datasetProxy(this); },
    get style() { return styleProxy(this); },
    get attributes() { return []; },
    getAttribute: function (k) {
      var key = String(k);
      return __nw_has_attr(this.__h, key) ? __nw_attr(this.__h, key) : null;
    },
    setAttribute: function (k, v) {
      var key = String(k);
      __nw_attr_set(this.__h, key, String(v));
      recordMutation(this, { type: 'attributes', attributeName: key, attributeNamespace: null,
                             oldValue: null });
    },
    hasAttribute: function (k) { return !!__nw_has_attr(this.__h, String(k)); },
    removeAttribute: function (k) {
      var key = String(k);
      __nw_attr_remove(this.__h, key);
      recordMutation(this, { type: 'attributes', attributeName: key, attributeNamespace: null,
                             oldValue: null });
    },
    toggleAttribute: function (k, force) {
      var has = this.hasAttribute(k);
      var on = force === undefined ? !has : !!force;
      if (on) this.setAttribute(k, ''); else this.removeAttribute(k);
      return on;
    },
    get textContent() { return __nw_text(this.__h); },
    set textContent(v) {
      __nw_text_set(this.__h, String(v));
      recordMutation(this, { type: 'childList', addedNodes: [], removedNodes: [],
                             previousSibling: null, nextSibling: null });
    },
    get innerText() { return __nw_text(this.__h); },
    set innerText(v) {
      __nw_text_set(this.__h, String(v));
      recordMutation(this, { type: 'childList', addedNodes: [], removedNodes: [],
                             previousSibling: null, nextSibling: null });
    },
    get outerText() { return __nw_text(this.__h); },
    get innerHTML() { return __nw_html(this.__h, 0); },
    // Scripts inserted through innerHTML never execute in a browser; only a
    // script element appended to the tree does. Rescanning here re-ran every
    // script on the page from inside a live guest call (Carbon's ad markup is
    // written with innerHTML), which is what broke the exec env.
    set innerHTML(v) {
      __nw_html_set(this.__h, String(v));
      recordMutation(this, { type: 'childList', addedNodes: [], removedNodes: [],
                             previousSibling: null, nextSibling: null });
    },
    get outerHTML() { return __nw_html(this.__h, 1); },
    insertAdjacentHTML: function (pos, html) {
      __nw_html_set(this.__h, String(html));
      recordMutation(this, { type: 'childList', addedNodes: [], removedNodes: [],
                             previousSibling: null, nextSibling: null });
    },
    get children() { return childrenOf(this); },
    get childElementCount() { return childrenOf(this).length; },
    get firstElementChild() { return childrenOf(this)[0] || null; },
    get lastElementChild() { var c = childrenOf(this); return c[c.length - 1] || null; },
    get childNodes() { return nodesOf(this); },
    get firstChild() { var c = nodesOf(this); return c[0] || null; },
    get lastChild() { var c = nodesOf(this); return c[c.length - 1] || null; },
    get parentElement() { var h = __nw_parent(this.__h); return h ? makeElement(h) : null; },
    get parentNode() { return this.parentElement; },
    get nextElementSibling() { return null; },
    get previousElementSibling() { return null; },
    get isConnected() { return true; },
    // Geometry comes from the host's last layout pass. Reading it flushes a
    // pending reflow (the host re-cascades and re-lays-out), which is the
    // forced-synchronous-layout contract scripts expect.
    get offsetWidth() { return nwRect(this.__h)[2]; },
    get offsetHeight() { return nwRect(this.__h)[3]; },
    // client* is the visible (padded) box, scroll* the scrollable extent. For a
    // box that does not scroll they agree with the border box, as in a browser.
    get clientWidth() { return nwScroll(this.__h)[2] || nwRect(this.__h)[2]; },
    get clientHeight() { return nwScroll(this.__h)[3] || nwRect(this.__h)[3]; },
    get scrollWidth() { return Math.max(nwScroll(this.__h)[2], nwRect(this.__h)[2]); },
    get scrollHeight() { return Math.max(nwScroll(this.__h)[1], nwRect(this.__h)[3]); },
    // The root element's scrollTop IS the window scroll (that is where
    // document.documentElement.scrollTop reads the page offset from).
    get scrollTop() {
      if ((__nw_tag(this.__h) || '') === 'html') return nwScroll(DOC)[0];
      return nwScroll(this.__h)[0];
    },
    set scrollTop(v) {
      var h = (__nw_tag(this.__h) || '') === 'html' ? DOC : this.__h;
      __nw_style_set(h, '__nw_scroll_top', String(v));
    },
    get scrollLeft() { return 0; },
    set scrollLeft(v) { __nw_style_set(this.__h, '__nw_scroll_left', String(v)); },
    scrollTo: function (x, y) {
      var top = (typeof x === 'object' && x) ? x.top : y;
      if (top !== undefined && top !== null) __nw_style_set(this.__h, '__nw_scroll_top', String(top));
    },
    scrollBy: function (x, y) {
      var dy = (typeof x === 'object' && x) ? x.top : y;
      if (dy) __nw_style_set(this.__h, '__nw_scroll_top', String(nwScroll(this.__h)[0] + dy));
    },
    getBoundingClientRect: function () {
      var r = nwRect(this.__h);
      return { x: r[0], y: r[1], left: r[0], top: r[1], right: r[0] + r[2],
               bottom: r[1] + r[3], width: r[2], height: r[3] };
    },
    getClientRects: function () { return []; },
    appendChild: function (child) {
      if (child === null || child === undefined) return child;
      // Inserting a fragment moves its children, the fragment itself never
      // becomes a child (HTML spec). jQuery's buildFragment relies on that.
      if (child.nodeType === 11) {
        var moved = child.childNodes.slice();
        for (var m = 0; m < moved.length; m++) this.appendChild(moved[m]);
        return child;
      }
      if (child.__h === undefined) {  // text node without a handle
        if (child.__frag) { for (var i = 0; i < child.children.length; i++) this.appendChild(child.children[i]); }
        else if (child.text !== undefined) { var t = document.createElement('span'); t.textContent = child.text; this.appendChild(t); }
        return child;
      }
      __nw_append(this.__h, child.__h);
      recordMutation(this, { type: 'childList', addedNodes: [child], removedNodes: [],
                             previousSibling: null, nextSibling: null });
      if (this.__afterInsert) this.__afterInsert(child);
      if (child.__scripts) child.__scripts();
      upgradeSubtree(child);
      return child;
    },
    // Ordered insertion. Routing this to appendChild put every insertBefore at
    // the end of the child list, so `after()` (build on it) and Vector's portlet
    // builders produced the wrong order; replaceWith() did not exist at all and
    // its TypeError aborted the whole Appearance panel build.
    insertBefore: function (child, ref) {
      if (child === null || child === undefined) return child;
      if (child.nodeType === 11) {
        var moved = child.childNodes.slice();
        for (var m = 0; m < moved.length; m++) this.insertBefore(moved[m], ref);
        return child;
      }
      if (child.__h === undefined) return child;
      __nw_insert(this.__h, child.__h, ref && ref.__h !== undefined ? ref.__h : 0);
      recordMutation(this, { type: 'childList', addedNodes: [child], removedNodes: [],
                             previousSibling: null, nextSibling: ref || null });
      if (child.__scripts) child.__scripts();
      return child;
    },
    before: function () {
      var parent = this.parentElement;
      if (!parent) return;
      for (var i = 0; i < arguments.length; i++) parent.insertBefore(arguments[i], this);
    },
    after: function () {
      var parent = this.parentElement;
      if (!parent) return;
      var ref = this.nextElementSibling;
      for (var i = 0; i < arguments.length; i++) parent.insertBefore(arguments[i], ref);
    },
    replaceWith: function () {
      var parent = this.parentElement;
      if (!parent) return;
      var ref = this.nextElementSibling;
      for (var i = 0; i < arguments.length; i++) parent.insertBefore(arguments[i], ref);
      parent.removeChild(this);
    },
    append: function () { for (var i = 0; i < arguments.length; i++) this.appendChild(arguments[i]); },
    prepend: function () { for (var i = 0; i < arguments.length; i++) this.appendChild(arguments[i]); },
    removeChild: function (child) {
      if (child) {
        __nw_remove(child.__h);
        recordMutation(this, { type: 'childList', addedNodes: [], removedNodes: [child],
                               previousSibling: null, nextSibling: null });
      }
      return child;
    },
    replaceChild: function (n, o) { this.appendChild(n); if (o) this.removeChild(o); return o; },
    remove: function () {
      var parent = this.parentElement;
      __nw_remove(this.__h);
      recordMutation(parent, { type: 'childList', addedNodes: [], removedNodes: [this],
                               previousSibling: null, nextSibling: null });
    },
    // Deep/shallow copy done natively: attributes and text nodes are not
    // reachable from JS (attributes getter is empty, childNodes only lists
    // elements), so an innerHTML round trip lost them.
    cloneNode: function (deep) { var h = __nw_clone(this.__h, !!deep); return h ? makeElement(h) : null; },
    contains: function (other) {
      var n = other;
      while (n) { if (n.__h === this.__h) return true; n = n.parentElement; }
      return false;
    },
    // Element-scoped: the query runs inside this node's subtree, not the whole
    // document. Vector's clientPreferences resolves its containers this way and
    // built no controls while these were document-wide (220 divs instead of 2).
    querySelector: function (sel) { return makeElement(__nw_qat_within(this.__h, String(sel), 0)); },
    querySelectorAll: function (sel) {
      var s = String(sel), n = __nw_qcount_within(this.__h, s), out = [];
      for (var i = 0; i < n; i++) { var e = makeElement(__nw_qat_within(this.__h, s, i)); if (e) out.push(e); }
      out.item = function (i) { return this[i] || null; };
      return out;
    },
    getElementsByClassName: function (c) { return this.querySelectorAll('.' + String(c).trim().split(/\s+/).join('.')); },
    getElementsByTagName: function (t) { return this.querySelectorAll(String(t)); },
    matches: function (sel) { return !!__nw_matches(this.__h, String(sel)); },
    webkitMatchesSelector: function (s) { return this.matches(s); },
    closest: function (sel) {
      var n = this;
      while (n) { if (n.matches && n.matches(sel)) return n; n = n.parentElement; }
      return null;
    },
    addEventListener: function (type, fn, opts) { addListener(this, type, fn, opts); },
    removeEventListener: function (type, fn) {
      var arr = listenersFor(this, type);
      if (!arr) return;
      for (var i = 0; i < arr.length; i++) if (arr[i].fn === fn) { arr.splice(i, 1); return; }
    },
    dispatchEvent: function (ev) {
      var r = fire(this, ev.type, ev, false);
      return !r.defaultPrevented;
    },
    click: function () { fire(this, 'click'); },
    focus: function () { setFocus(this); },
    blur: function () { if (focusedH === this.__h) setFocus(null); },
    // <dialog>: showModal()/close() toggle `open` and mark the element so the
    // painter draws the ::backdrop layer under it. `returnValue` and the close
    // event are what modal libraries listen for.
    showModal: function () {
      __nw_attr_set(this.__h, 'open', '');
      __nw_attr_set(this.__h, 'data-nw-modal', '1');
      this.__open = true;
      fire(this, 'open', {});
    },
    show: function () { __nw_attr_set(this.__h, 'open', ''); this.__open = true; fire(this, 'open', {}); },
    close: function (v) {
      if (v !== undefined) this.returnValue = String(v);
      __nw_attr_remove(this.__h, 'open');
      __nw_attr_remove(this.__h, 'data-nw-modal');
      this.__open = false;
      fire(this, 'close', {});
    },
    scrollIntoView: function () {},
    setSelectionRange: function () {},
    select: function () {},
    getContext: function () { return null; },
    // Runs *this* node if it is a script. A script inserted with appendChild
    // executes; one that arrived inside innerHTML never does (HTML spec), and
    // scanning the whole document here re-ran every script on the page — Carbon
    // ships a copy of its own <script> inside its ad markup, so the loader ran
    // twice and appended the ad twice.
    __scripts: function () {
      var tag = '';
      try { tag = __nw_tag(this.__h); } catch (e) { return; }
      if (tag !== 'script' || !this.src) return;
      var isModule = (this.getAttribute('type') || '').indexOf('module') >= 0;
      var rc = __nw_run_script(resolveURL(this.src), isModule ? 1 : 0, this.__h);
      if (rc === 0) fire(this, 'load');
      else fire(this, 'error');
    }
  };

  // DOM constructor identities. Libraries (React 18 included) test
  // `node instanceof HTMLElement` / `document instanceof Document`, and an
  // undefined right-hand side throws "invalid 'instanceof' right operand"
  // inside React's scheduler. Each pseudo-constructor answers through
  // Symbol.hasInstance because wrappers are plain `Object.create(ElementProto)`.
  function domCtor(name, test) {
    var C = function () {};
    C.prototype = ElementProto;
    try { Object.defineProperty(C, Symbol.hasInstance, { value: test }); } catch (e) {}
    globalThis[name] = C;
    return C;
  }
  domCtor('Node', function (o) { return !!o && o.__h !== undefined; });
  domCtor('Element', function (o) { return !!o && o.__h !== undefined && o.__h !== 0; });
  domCtor('HTMLElement', function (o) { return !!o && o.__h !== undefined && o.__h !== 0; });
  domCtor('SVGElement', function (o) { return !!o && o.__h !== undefined && o.__h !== 0; });
  domCtor('HTMLIFrameElement', function (o) { return !!o && o.__h !== undefined; });
  domCtor('HTMLInputElement', function (o) { return !!o && o.__h !== undefined; });
  domCtor('HTMLButtonElement', function (o) { return !!o && o.__h !== undefined; });
  domCtor('Document', function (o) { return o === document || (o && o.nodeType === 9); });
  domCtor('DocumentFragment', function (o) { return !!o && !!o.__frag; });
  domCtor('Text', function (o) { return !!o && !!o.__text; });
  domCtor('HTMLDocument', function (o) { return o === document; });
  domCtor('Window', function (o) { return o === globalThis; });
  domCtor('HTMLCollection', function (o) { return !!o && Array.isArray(o); });
  domCtor('NodeList', function (o) { return !!o && Array.isArray(o); });
  domCtor('Event', function (o) { return !!o && typeof o.type === 'string' && 'bubbles' in o; });
  domCtor('MouseEvent', function (o) { return !!o && typeof o.type === 'string'; });
  domCtor('CustomEvent', function (o) { return !!o && typeof o.type === 'string'; });

  // Real event constructors. `domCtor` above only registers a brand for
  // `instanceof`; a page that *creates* an event — `new KeyboardEvent('keydown',
  // {key:'k', metaKey:true})` is how Bootstrap's docs search opens its modal —
  // got either a ReferenceError (KeyboardEvent did not exist) or an object with
  // no `key`, so the handler its click installed never matched and the modal
  // never appeared. A synthesized event carries its init dict through dispatch.
  function defineEventCtor(name, base) {
    function C(type, init) {
      var ev = makeEvent(type, init || {});
      for (var k in (init || {})) ev[k] = init[k];
      ev.isTrusted = false;
      ev.constructor = C;
      if (base && base.prototype) Object.setPrototypeOf(ev, C.prototype);
      return ev;
    }
    C.prototype = Object.create(base && base.prototype ? base.prototype : Object.prototype);
    C.prototype.constructor = C;
    globalThis[name] = C;
  }
  var baseEvent = globalThis.Event;
  var baseMouse = globalThis.MouseEvent || baseEvent;
  var baseCustom = globalThis.CustomEvent || baseEvent;
  defineEventCtor('Event', baseEvent);
  defineEventCtor('MouseEvent', baseMouse);
  defineEventCtor('PointerEvent', baseMouse);
  defineEventCtor('KeyboardEvent', baseEvent);
  defineEventCtor('CustomEvent', baseCustom);
  defineEventCtor('FocusEvent', baseEvent);
  defineEventCtor('InputEvent', baseEvent);
  defineEventCtor('SubmitEvent', baseEvent);

  // Attributes that browsers reflect as element properties.
  var reflected = { src: 1, href: 1, rel: 1, type: 1, media: 1, title: 1, alt: 1, width: 1, height: 1,
                    placeholder: 1, name: 1, target: 1, role: 1, tabindex: 1, action: 1, method: 1,
                    value: 1, content: 1, lang: 1, dir: 1, download: 1, integrity: 1, crossorigin: 1,
                    referrerpolicy: 1, pattern: 1, min: 1, max: 1, step: 1, id: 0 };
  Object.keys(reflected).forEach(function (k) {
    if (!reflected[k]) return;
    Object.defineProperty(shared, k, {
      // IDL string attributes are "" when absent, never null. Google's page
      // config walks every <img> and calls `d.src.substring(0,5)`; with a null
      // src the whole config script threw and stopped styling the page.
      get: function () { var v = this.getAttribute(k); return v == null ? '' : v; },
      set: function (v) { this.setAttribute(k, String(v)); },
      configurable: true
    });
  });
  ['defer', 'async', 'disabled', 'checked', 'hidden', 'required', 'readOnly', 'multiple', 'selected', 'open', 'autofocus'].forEach(function (k) {
    var attr = k === 'readOnly' ? 'readonly' : k.toLowerCase();
    Object.defineProperty(shared, k, {
      get: function () { return this.hasAttribute(attr); },
      set: function (v) { if (v) this.setAttribute(attr, ''); else this.removeAttribute(attr); },
      configurable: true
    });
  });


  // getOwnPropertyNames, not keys: the reflected-property accessors above are
  // defined with Object.defineProperty (non-enumerable), so Object.keys skipped
  // them and `el.hidden = false` quietly set a plain JS property while the
  // attribute — and therefore `[hidden]{display:none}` — stayed put.
  // Object.keys misses accessors installed with defineProperty (they are
  // non-enumerable), so `el.hidden = false` used to set a plain JS property and
  // leave the attribute in place. Copy the enumerable methods plus the boolean
  // reflected properties explicitly — copying every accessor made the wasm heap
  // explode on real pages.
  var methodKeys = Object.keys(shared);
  ['hidden', 'disabled', 'checked', 'required', 'readOnly', 'multiple', 'selected',
   'open', 'autofocus', 'defer', 'async'].forEach(function (k) {
    if (methodKeys.indexOf(k) < 0) methodKeys.push(k);
  });
  // Reflected string attributes (src, href, width, ...) are accessors installed
  // with defineProperty as well, so Object.keys misses them and `el.src` read as
  // undefined. Carbon parses its serve/placement params out of el.src, so the ad
  // request went out as `/ads/.json?segment=placement:` and never returned ads.
  Object.keys(reflected).forEach(function (k) {
    if (reflected[k] && methodKeys.indexOf(k) < 0) methodKeys.push(k);
  });
  methodKeys.forEach(function (k) {
    var d = Object.getOwnPropertyDescriptor(shared, k);
    if (!d) return;
    try { Object.defineProperty(ElementProto, k, d); } catch (e) {}
  });
  globalThis.Element = function Element() {};
  globalThis.Element.prototype = ElementProto;
  globalThis.HTMLElement = globalThis.Element;
  globalThis.Node = globalThis.Element;


  // ---- document -----------------------------------------------------------
  var cookieJar = {};
  var document = {
    __h: DOC,
    nodeType: 9,
    get documentElement() { return makeElement(__nw_qat('html', 0)); },
    get head() { return makeElement(__nw_qat('head', 0)); },
    get body() { return makeElement(__nw_qat('body', 0)); },
    get title() { var t = __nw_qat('title', 0); return t ? __nw_text(t) : ''; },
    set title(v) { var t = __nw_qat('title', 0); if (t) __nw_text_set(t, String(v)); },
    get readyState() { return 'complete'; },
    get currentScript() { return null; },
    get location() { return globalThis.location; },
    get defaultView() { return globalThis; },
    getElementById: function (id) { return makeElement(__nw_qat('#' + String(id).replace(/^\#/, ''), 0)); },
    querySelector: function (sel) { return makeElement(__nw_qat(String(sel), 0)); },
    querySelectorAll: function (sel) {
      var s = String(sel), n = __nw_qcount(s), out = [];
      for (var i = 0; i < n; i++) { var e = makeElement(__nw_qat(s, i)); if (e) out.push(e); }
      out.item = function (i) { return this[i] || null; };
      return out;
    },
    getElementsByClassName: function (c) { return document.querySelectorAll('.' + String(c).trim().split(/\s+/).join('.')); },
    getElementsByTagName: function (t) { return document.querySelectorAll(String(t)); },
    getElementsByName: function (n) { return document.querySelectorAll('[name="' + n + '"]'); },
    createElement: function (tag) { return makeElement(__nw_create(DOC, String(tag))); },
    createElementNS: function (ns, tag) { return makeElement(__nw_create(DOC, String(tag))); },
    createTextNode: function (t) {
      var n = makeNode(__nw_create(DOC, '#text'));
      n.textContent = String(t);
      return n;
    },
    // A real child-only container: appending into it and then appending the
    // fragment moves the children (appendChild splices on insert).
    createDocumentFragment: function () { return makeNode(__nw_create(DOC, '#fragment')); },
    createComment: function (t) { return makeNode(__nw_create(DOC, '#text')); },
    // A detached html>head>body tree with a document-shaped facade. jQuery's
    // support probe calls this at load time (support.createHTMLDocument) and
    // parseHTML uses it for parsing in an inert document.
    implementation: {
      hasFeature: function () { return true; },
      createHTMLDocument: function (title) {
        var root = makeNode(__nw_create(DOC, 'html'));
        var head = makeNode(__nw_create(DOC, 'head'));
        var body = makeNode(__nw_create(DOC, 'body'));
        root.appendChild(head);
        root.appendChild(body);
        var d = Object.create(document);
        Object.defineProperties(d, {
          __h: { value: root.__h },
          nodeType: { value: 9 },
          documentElement: { value: root },
          head: { value: head },
          body: { value: body },
          childNodes: { get: function () { return [root]; } },
          defaultView: { get: function () { return null; } },
          readyState: { get: function () { return 'complete'; } }
        });
        if (title) head.appendChild(document.createTextNode(String(title)));
        return d;
      },
      createDocument: function () { return document.implementation.createHTMLDocument(''); }
    },
    importNode: function (n) { return n; },
    adoptNode: function (n) { return n; },
    addEventListener: function (type, fn) { addListener(document, type, fn); },
    removeEventListener: function () {},
    // Pass the event through: dropping it built a fresh empty event, so a
    // synthesized `new KeyboardEvent('keydown', {key:'k'})` reached document
    // listeners with `e.key === undefined` and nothing reacted (this is how
    // Bootstrap's docs search opens its modal).
    dispatchEvent: function (ev) { return fire(document, ev.type, ev); },
    write: function () {},
    writeln: function () {},
    close: function () {},
    hasFocus: function () { return true; },
    get activeElement() { return focusedH ? makeElement(focusedH) : document.body; },
    get visibilityState() { return 'visible'; },
    get hidden() { return false; },
    // Cookies are SESSION-ONLY and live in this JS context: nothing is written
    // to disk, no profile, no jar outside the process. Set and read work so a
    // page that round-trips a cookie functions; closing the tab/process drops
    // every one of them.
    get cookie() {
      var out = [];
      for (var k in cookieJar) out.push(k + '=' + cookieJar[k]);
      return out.join('; ');
    },
    set cookie(v) {
      var s = String(v);
      var eq = s.indexOf('=');
      if (eq <= 0) return;
      var name = s.slice(0, eq).trim();
      var value = s.slice(eq + 1).split(';')[0].trim();
      if (!name) return;
      // `Max-Age=0` / an expiry in the past deletes it.
      if (/max-age=0/i.test(s)) { delete cookieJar[name]; return; }
      cookieJar[name] = value;
    }
  };
  globalThis.document = document;
  globalThis.window = globalThis;
  globalThis.self = globalThis;
  globalThis.frames = globalThis;
  globalThis.top = globalThis;
  globalThis.parent = globalThis;

  globalThis.getComputedStyle = function (el) {
    return el && el.__h !== undefined ? styleProxy(el) : styleProxy({ __h: DOC });
  };

  // ---- platform -----------------------------------------------------------
  globalThis.navigator = {
    userAgent: 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0 Safari/537.36 nordwind/0.1',
    appName: 'Netscape', appVersion: '5.0 (X11)', platform: 'Linux x86_64',
    language: 'en-US', languages: ['en-US', 'en'], cookieEnabled: true, onLine: true,
    doNotTrack: null, hardwareConcurrency: 4, maxTouchPoints: 0, vendor: '',
    clipboard: { writeText: function () { return resolved(undefined); }, readText: function () { return resolved(''); } },
    sendBeacon: function () { return true; }
  };
  globalThis.location = {
    href: BASE, protocol: (BASE.match(/^[a-z]+:/i) || [''])[0],
    host: (BASE.match(/^[a-z]+:\/\/([^\/]+)/i) || ['', ''])[1],
    hostname: (BASE.match(/^[a-z]+:\/\/([^\/:]+)/i) || ['', ''])[1],
    port: '', pathname: BASE.replace(/^[a-z]+:\/\/[^\/]+/i, '') || '/',
    search: '', hash: '', origin: (BASE.match(/^[a-z]+:\/\/[^\/]+/i) || [''])[0],
    assign: function () {}, replace: function () {}, reload: function () {},
    toString: function () { return BASE; }
  };
  function URL(u, b) {
    var href = resolveURL(u === undefined ? (b || BASE) : u);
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
    this.searchParams = new URLSearchParams(this.search);
    this.toString = function () { return this.href; };
  }
  URL.prototype.toString = function () { return this.href; };
  URL.createObjectURL = function () { return 'blob:nordwind'; };
  URL.revokeObjectURL = function () {};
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
    this.get = function (k) { for (var i = 0; i < pairs.length; i++) if (pairs[i][0] === k) return pairs[i][1]; return null; };
    this.getAll = function (k) { var o = []; pairs.forEach(function (p) { if (p[0] === k) o.push(p[1]); }); return o; };
    this.has = function (k) { return this.get(k) !== null; };
    this.append = function (k, v) { pairs.push([String(k), String(v)]); };
    this.set = function (k, v) { for (var i = 0; i < pairs.length; i++) if (pairs[i][0] === k) { pairs[i][1] = String(v); return; } pairs.push([String(k), String(v)]); };
    this.delete = function (k) { for (var i = pairs.length - 1; i >= 0; i--) if (pairs[i][0] === k) pairs.splice(i, 1); };
    this.forEach = function (fn) { pairs.forEach(function (p) { fn(p[1], p[0]); }); };
    this.toString = function () { return pairs.map(function (p) { return encodeURIComponent(p[0]) + '=' + encodeURIComponent(p[1]); }).join('&'); };
  };
  // performance.now() must follow the engine's virtual clock, not the host's
  // wall clock: a page that timestamps animation frames has to see the same time
  // the screenshot was taken at. The host build may already define `performance`
  // (with a non-writable `now`), so replace the object defensively.
  var nwPerf = {
    now: function () { return clock; }, timeOrigin: Date.now(),
    mark: function () {}, measure: function () {}, getEntriesByName: function () { return []; }
  };
  try {
    globalThis.performance = nwPerf;
  } catch (e) {
    try { Object.defineProperty(globalThis, 'performance', { value: nwPerf, configurable: true }); } catch (e2) {}
  }
  globalThis.matchMedia = function (q) {
    return { media: String(q), matches: false, addListener: function () {}, removeListener: function () {},
             addEventListener: function () {}, removeEventListener: function () {}, onchange: null };
  };
  globalThis.devicePixelRatio = 1;
  globalThis.innerWidth = __nw_viewport(0) || 1280;
  globalThis.innerHeight = __nw_viewport(1) || 800;
  globalThis.outerWidth = globalThis.innerWidth; globalThis.outerHeight = globalThis.innerHeight;
  // The window scrolls the document: reading it goes through the document node,
  // and scrollTo() sets that node's offset (layout then moves sticky boxes and
  // the viewport scrollbar with it).
  globalThis.scrollX = 0;
  try {
    Object.defineProperty(globalThis, 'scrollY', { get: function () { return nwScroll(0)[0]; }, configurable: true });
    Object.defineProperty(globalThis, 'pageYOffset', { get: function () { return nwScroll(0)[0]; }, configurable: true });
  } catch (e) { globalThis.scrollY = 0; globalThis.pageYOffset = 0; }
  globalThis.pageXOffset = 0;
  globalThis.scrollTo = function (x, y) {
    var top = (typeof x === 'object' && x) ? (x.top || 0) : (y || 0);
    __nw_style_set(0, '__nw_scroll_top', String(top));
  };
  // `window.scroll` is the same function as `scrollTo` in every browser; the
  // Wikipedia portal calls it unconditionally from its ready handler, and a
  // missing alias aborted the whole script ("TypeError: not a function").
  globalThis.scroll = globalThis.scrollTo;
  globalThis.scrollBy = function (x, y) {
    var dy = (typeof x === 'object' && x) ? (x.top || 0) : (y || 0);
    __nw_style_set(0, '__nw_scroll_top', String(nwScroll(0)[0] + dy));
  };
  globalThis.screen = { width: globalThis.innerWidth, height: globalThis.innerHeight,
                        availWidth: globalThis.innerWidth, availHeight: globalThis.innerHeight, colorDepth: 24 };
  function NoopObserver() {
    this.observe = function () {}; this.unobserve = function () {};
    this.disconnect = function () {}; this.takeRecords = function () { return []; };
  }
  // IntersectionObserver/ResizeObserver must actually fire: Carbon's ad loader
  // gates its JSON fetch behind rootObserve(), so a no-op observer means the ad
  // never loads (an empty .bd-masthead-ad and a page ~480px short). The engine
  // has no scroll position or live geometry to report, so the honest answer is
  // "everything is on screen at its declared size": fire once per observe() on
  // the timer queue, with the element's requested box.
  function boxOf(el) {
    var w = 0, h = 0;
    try { var r = el.getBoundingClientRect(); w = r.width; h = r.height; } catch (e) {}
    if (!w) { var a = parseInt(el.getAttribute ? el.getAttribute('width') : '', 10); if (a > 0) w = a; }
    if (!h) { var b = parseInt(el.getAttribute ? el.getAttribute('height') : '', 10); if (b > 0) h = b; }
    // No geometry before layout: report the viewport width rather than 0.
    // Carbon toggles its narrow format when contentRect.width < 200.
    if (!w) w = globalThis.innerWidth || 1280;
    return { x: 0, y: 0, top: 0, left: 0, right: w, bottom: h, width: w, height: h };
  }
  // ---- MutationObserver ----------------------------------------------------
  // Real records, not a stub: every mutation point below calls recordMutation()
  // with a spec-shaped record, observers filter by their scope/options at record
  // time, and delivery happens on the microtask queue (deliverMutations is called
  // from the timer/microtask drains and each frame). Widgets that wait for their
  // own insertion callback — Bootstrap's tooltips, Carbon's ad loader, any
  // framework's effect scheduler — now get it.
  var moObservers = [];
  var moQueue = [];        // pending records, each already scoped to observers
  var moDelivering = false;
  function moWants(obs, type) {
    var o = obs.__opts;
    if (type === 'attributes') return !!o.attributes;
    if (type === 'characterData') return !!o.characterData;
    return !!o.childList;
  }
  function moInScope(obs, node) {
    var t = obs.__target;
    if (!t || !node) return false;
    if (!obs.__opts.subtree) return node.__h === t.__h;
    var n = node;
    while (n && n.__h !== undefined) {
      if (n.__h === t.__h) return true;
      n = n.parentElement;
    }
    return false;
  }
  function recordMutation(target, rec) {
    if (!moObservers.length || !target) return;
    rec.target = target;
    var n = 0;
    for (var i = 0; i < moObservers.length; i++) {
      var obs = moObservers[i];
      if (!moWants(obs, rec.type)) continue;
      if (!moInScope(obs, target)) continue;
      obs.__queue.push(rec);
      n++;
    }
    if (n) {
      // Bound the queue: a page that mutates on every scroll would otherwise
      // accumulate records faster than the microtask drain removes them, and
      // each event got slower than the last.
      if (moQueue.length > 4096) { moQueue.length = 0; for (var q = 0; q < moObservers.length; q++) moObservers[q].__queue.length = 0; }
      moQueue.push(rec);
    }
  }
  function deliverMutations() {
    if (moDelivering || !moQueue.length) return;
    moDelivering = true;
    for (var guard = 0; guard < 8 && moQueue.length; guard++) {
      moQueue = [];
      for (var k = 0; k < moObservers.length; k++) {
        var o = moObservers[k];
        if (!o.__queue.length) continue;
        var recs = o.__queue; o.__queue = [];
        try { o.__cb(recs, o); } catch (e) { __nw_log('MutationObserver: ' + e); }
      }
    }
    moDelivering = false;
  }
  globalThis.MutationObserver = function (cb) {
    var self = this;
    this.__cb = cb; this.__queue = []; this.__target = null; this.__opts = {};
    this.observe = function (target, opts) {
      self.__target = target;
      self.__opts = opts || {};
      if (moObservers.indexOf(self) < 0) moObservers.push(self);
    };
    this.disconnect = function () {
      self.__queue = []; self.__target = null;
      var i = moObservers.indexOf(self);
      if (i >= 0) moObservers.splice(i, 1);
    };
    this.takeRecords = function () { var r = self.__queue; self.__queue = []; return r; };
  };
  globalThis.IntersectionObserver = function (cb) {
    var live = true, seen = [];
    this.observe = function (el) {
      if (!live || typeof cb !== 'function') return;
      // Once per element: Carbon's loader appends its whole ad tree from the
      // callback, so a second delivery duplicated #carbonads and doubled the
      // slot's height (160px became 302px).
      // By node handle, not object identity: every query returns a fresh
      // wrapper for the same node, so el !== el.
      var key = (el && el.__h) || el;
      if (seen.indexOf(key) >= 0) return;
      seen.push(key);
      schedule(function () {
        if (!live) return;
        var r = boxOf(el);
        cb([{ target: el, isIntersecting: true, intersectionRatio: 1, boundingClientRect: r,
              intersectionRect: r, rootBounds: null, time: Date.now() }], this);
      }, 1, false);
    };
    this.unobserve = function () {};
    this.disconnect = function () { live = false; };
    this.takeRecords = function () { return []; };
  };
  globalThis.ResizeObserver = function (cb) {
    this.observe = function (el) {
      if (typeof cb !== 'function') return;
      schedule(function () {
        var r = boxOf(el);
        cb([{ target: el, contentRect: r, borderBoxSize: [{ inlineSize: r.width, blockSize: r.height }],
              contentBoxSize: [{ inlineSize: r.width, blockSize: r.height }] }], this);
      }, 1, false);
    };
    this.unobserve = function () {};
    this.disconnect = function () {};
  };
  globalThis.PerformanceObserver = NoopObserver;
  if (!globalThis.Image) {
    globalThis.Image = function () {
      var el = document.createElement('img');
      return el;
    };
  }
  globalThis.requestIdleCallback = function (fn) { return schedule(function () { try { fn({ didTimeout: false, timeRemaining: function () { return 5; } }); } catch (e) {} }, 1, false); };
  globalThis.cancelIdleCallback = globalThis.clearTimeout;
  globalThis.structuredClone = function (v) {
    if (typeof structuredClone.native === 'function') return structuredClone.native(v);
    try { return JSON.parse(JSON.stringify(v)); } catch (e) { return v; }
  };
  function storage() {
    var data = {};
    return { getItem: function (k) { return Object.prototype.hasOwnProperty.call(data, k) ? data[k] : null; },
             setItem: function (k, v) { data[k] = String(v); },
             removeItem: function (k) { delete data[k]; }, clear: function () { data = {}; },
             key: function (i) { return Object.keys(data)[i] || null; },
             get length() { return Object.keys(data).length; } };
  }
  globalThis.localStorage = storage();
  globalThis.sessionStorage = storage();
  // The engine owns the selection (it hit-tests glyphs); the shim only exposes
  // it. The host writes the selected text onto the document node, so
  // getSelection().toString() returns exactly what is highlighted.
  function selectionObject() {
    var read = function () {
      try { return __nw_attr(DOC, 'data-nw-selection') || ''; } catch (e) { return ''; }
    };
    return {
      toString: read,
      get rangeCount() { return read() ? 1 : 0; },
      get isCollapsed() { return read() === ''; },
      get type() { return 'Range'; },
      removeAllRanges: function () { __nw_attr_set(DOC, 'data-nw-selection', ''); },
      collapse: function () { __nw_attr_set(DOC, 'data-nw-selection', ''); },
      addRange: function () {},
      getRangeAt: function () { return { toString: read, getBoundingClientRect: function () { return { x: 0, y: 0, width: 0, height: 0, top: 0, left: 0 }; } }; },
      selectAllChildren: function () {}
    };
  }
  globalThis.getSelection = selectionObject;
  document.getSelection = selectionObject;
  document.createRange = function () {
    return { setStart: function () {}, setEnd: function () {},
             cloneContents: function () { return document.createDocumentFragment(); },
             toString: function () { return ''; },
             getBoundingClientRect: function () { return { x: 0, y: 0, width: 0, height: 0 }; } };
  };
  // (scrollTo/scrollBy are defined with the window scroll surface above; a stub
  // here silently swallowed the real ones, which is why window.scrollTo did
  // nothing.)
  globalThis.history = { pushState: function () {}, replaceState: function () {}, back: function () {}, forward: function () {}, go: function () {}, state: null, length: 1 };
  // ---- dialogs ------------------------------------------------------------
  // There is no user, so alert/confirm/prompt are policy: everything is logged,
  // `confirm` answers false and `prompt` null unless the host was told to
  // accept (`--dialogs=accept`).
  var NW_DIALOGS = '@NW_DIALOG_POLICY@';
  function dialogPolicy() { return NW_DIALOGS; }
  globalThis.alert = function (msg) {
    __nw_log('alert: ' + msg);
  };
  globalThis.confirm = function (msg) {
    __nw_log('confirm: ' + msg);
    return dialogPolicy().indexOf('accept') >= 0;
  };
  globalThis.prompt = function (msg, def) {
    __nw_log('prompt: ' + msg);
    if (dialogPolicy().indexOf('accept') < 0) return null;
    return def === undefined ? '' : String(def);
  };
  globalThis.open = function () { return null; };
  globalThis.close = function () {};
  globalThis.focus = function () {};
  globalThis.blur = function () {};
  globalThis.addEventListener = function (type, fn) { addListener(globalThis, type, fn); };
  globalThis.removeEventListener = function () {};
  globalThis.dispatchEvent = function (ev) { return fire(globalThis, ev.type, ev); };
  // The document lifecycle events were never fired, so frameworks that wait for
  // DOMContentLoaded (MediaWiki's ResourceLoader processes its RLQ queue there)
  // never started their deferred work — the skin modules were never requested.
  globalThis.__nw_dom_ready = function () {
    fire(document, 'DOMContentLoaded', { bubbles: false, cancelable: false });
    fire(globalThis, 'load', { bubbles: false, cancelable: false });
  };

  var log = function () {
    __nw_log(Array.prototype.slice.call(arguments).map(function (a) {
      try { return typeof a === 'string' ? a : JSON.stringify(a); } catch (e) { return String(a); }
    }).join(' '));
  };
  globalThis.console = { log: log, info: log, warn: log, error: log, debug: log, trace: log,
                         group: function () {}, groupEnd: function () {}, table: log, dir: log,
                         time: function () {}, timeEnd: function () {}, assert: function () {} };

  globalThis.XMLHttpRequest = function () {
    var self = this;
    this.readyState = 0; this.status = 0; this.responseText = ''; this.response = '';
    this.open = function (method, url) { self.__url = url; self.readyState = 1; };
    this.setRequestHeader = function () {};
    this.getResponseHeader = function () { return null; };
    this.send = function () {
      self.responseText = __nw_fetch(resolveURL(self.__url)) || '';
      self.response = self.responseText;
      self.status = self.responseText ? 200 : 404;
      self.readyState = 4;
      if (self.onreadystatechange) self.onreadystatechange();
      if (self.onload) self.onload();
    };
    this.abort = function () {};
    this.addEventListener = function () {};
  };

  // ---- workers ------------------------------------------------------------
  // One JS context, so a Worker runs its script in the same sandbox: no
  // parallelism, no separate globals beyond the `self` object we hand it, but
  // message plumbing, onmessage and termination behave like a Worker.
  globalThis.Worker = function (url) {
    var self = this, scope = {};
    this.onmessage = null; this.onerror = null;
    this.__listeners = {};
    this.postMessage = function (data) {
      var ev = { data: data, target: scope };
      if (typeof scope.onmessage === 'function') { try { scope.onmessage(ev); } catch (e) { __nw_log('worker: ' + e); } }
    };
    this.terminate = function () { self.__dead = true; };
    this.addEventListener = function (t, fn) { (self.__listeners[t] || (self.__listeners[t] = [])).push(fn); };
    this.removeEventListener = function () {};
    // A worker script's first line is usually self.addEventListener('message', …);
    // a scope without it died with "TypeError: not a function" and the page's
    // search then sat on its skeleton forever (pagefind runs searches in a
    // shared worker and only falls back to the main thread on an error event,
    // which we never fired).
    scope.importScripts = function () {};
    scope.addEventListener = function (t, fn) {
      (self.__listeners[t] || (self.__listeners[t] = [])).push(fn);
    };
    scope.removeEventListener = function (t, fn) {
      var ls = self.__listeners[t];
      if (!ls) return;
      self.__listeners[t] = ls.filter(function (f) { return f !== fn; });
    };
    scope.dispatchEvent = function (ev) {
      var ls = self.__listeners[ev.type] || [];
      for (var i = 0; i < ls.length; i++) { try { ls[i](ev); } catch (e) { __nw_log('worker: ' + e); } }
      return true;
    };
    scope.self = scope;
    scope.location = globalThis.location;
    scope.postMessage = function (data) {
      var ev = { data: data };
      if (typeof self.onmessage === 'function') self.onmessage(ev);
      (self.__listeners.message || []).forEach(function (fn) { try { fn(ev); } catch (e) {} });
    };
    scope.close = function () { self.__dead = true; };
    var src = __nw_fetch(resolveURL(url));
    if (src) {
      try {
        (new Function('self', 'postMessage', 'onmessage', src))(scope, scope.postMessage, null);
        if (typeof scope.onmessage === 'function') self.onmessage = function (ev) { scope.onmessage(ev); };
      } catch (e) { __nw_log('worker load: ' + e); }
    }
  };

  // ---- crypto -------------------------------------------------------------
  // Pages use it for ids and for hashing-free randomness; pagefind's unique-id
  // generator is one (`crypto.randomUUID`). Deterministic randomness is not a
  // security property here — nothing in the engine trusts it for secrets.
  if (!globalThis.crypto) globalThis.crypto = {};
  if (!globalThis.crypto.getRandomValues) {
    globalThis.crypto.getRandomValues = function (arr) {
      for (var i = 0; i < arr.length; i++) arr[i] = (Math.random() * 256) | 0;
      return arr;
    };
  }
  if (!globalThis.crypto.randomUUID) {
    globalThis.crypto.randomUUID = function () {
      var h = '0123456789abcdef', out = '';
      for (var i = 0; i < 36; i++) {
        if (i === 8 || i === 13 || i === 18 || i === 23) { out += '-'; continue; }
        if (i === 14) { out += '4'; continue; }
        var r = (Math.random() * 16) | 0;
        if (i === 19) r = (r & 3) | 8;
        out += h.charAt(r);
      }
      return out;
    };
  }

  // ---- MessageChannel -----------------------------------------------------
  // Not a port pair, just the API: a message posted on one side is delivered to
  // the other side's onmessage on the timer queue (a microtask would reorder it
  // in front of the code that just posted).
  if (!globalThis.MessageChannel) {
    globalThis.MessageChannel = function () {
      var self = this;
      function port(other) {
        this.onmessage = null;
        this.other = other;
        this.postMessage = function (data) {
          setTimeout(function () {
            if (other.onmessage) other.onmessage({ data: data, target: other });
          }, 0);
        };
        this.start = function () {};
        this.close = function () {};
      }
      var a = new port(null), b = new port(a);
      a.other = b;
      self.port1 = a;
      self.port2 = b;
    };
  }

  // ---- service worker -----------------------------------------------------
  // Registration resolves (pages that gate on it keep booting) and the Cache
  // API is backed by an in-memory map. Nothing survives the process, and no
  // fetch is intercepted: `fetch` events are recorded, not honoured.
  if (!globalThis.navigator) globalThis.navigator = {};
  var __swCaches = {};
  function makeCache(name) {
    var store = __swCaches[name] || (__swCaches[name] = {});
    return {
      put: function (req, res) { store[String(req && req.url || req)] = res; return Promise.resolve(); },
      match: function (req) { return Promise.resolve(store[String(req && req.url || req)]); },
      add: function (req) { return this.put(req, { url: String(req) }); },
      addAll: function (list) { var self = this; return Promise.all((list || []).map(function (r) { return self.add(r); })); },
      delete: function (req) { delete store[String(req && req.url || req)]; return Promise.resolve(true); },
      keys: function () { return Promise.resolve(Object.keys(store)); }
    };
  }
  globalThis.caches = {
    open: function (name) { return Promise.resolve(makeCache(name || 'default')); },
    match: function (req) { return Promise.resolve(Object.keys(__swCaches).map(function (n) { return __swCaches[n][String(req && req.url || req)]; }).filter(Boolean)[0]); },
    keys: function () { return Promise.resolve(Object.keys(__swCaches)); },
    delete: function (name) { delete __swCaches[name]; return Promise.resolve(true); }
  };
  if (!globalThis.navigator.serviceWorker) {
    globalThis.navigator.serviceWorker = {
      controller: null,
      ready: Promise.resolve({ active: { state: 'activated', postMessage: function () {} } }),
      register: function (url) {
        __nw_log('serviceWorker.register: ' + url + ' (no fetch interception)');
        return Promise.resolve({ scope: '/', active: { state: 'activated' }, installing: null,
                                 waiting: null, update: function () { return Promise.resolve(); },
                                 unregister: function () { return Promise.resolve(true); } });
      },
      getRegistration: function () { return Promise.resolve(undefined); },
      addEventListener: function () {}
    };
  }

  // ---- page WebAssembly ---------------------------------------------------
  // Compiled by the host (WAMR) into a fresh instance; imports are not wired,
  // so a module that imports from env will fail to instantiate — the shim says
  // so instead of faking success.
  // ---- page WebAssembly ---------------------------------------------------
  // A page's module runs natively in WAMR (host side); JS and that module cannot
  // share memory here, so the bridge is:
  //   * bytes in  — one byte per native call into a host blob,
  //   * memory    — a Proxy view whose reads/writes are single-byte natives,
  //   * exports   — Proxy functions routed through nw_wasm_call.
  // Slow by design, correct by construction; the alternative (a JS-side wasm
  // interpreter) is an order of magnitude slower still.
  var RealUint8 = globalThis.Uint8Array;

  function memView(id, size, base, len) {
    base = base || 0;
    len = (len === undefined) ? Math.max(0, size - base) : len;
    var api = { __nwMemId: id, __nwMemSize: size, __nwMemBase: base,
                length: len, byteLength: len, byteOffset: base, buffer: undefined };
    return new Proxy(api, {
      get: function (t, k) {
        if (typeof k !== 'string') return undefined;
        if (k in t) return t[k];
        if (k === 'set') return function (src, off) {
          off = off === undefined ? 0 : (off | 0);
          for (var i = 0; i < src.length; i++) __nw_wasm_mem_set_u8(id, base + off + i, src[i] | 0);
        };
        if (k === 'fill') return function (v) {
          for (var i = 0; i < len; i++) __nw_wasm_mem_set_u8(id, base + i, v | 0);
        };
        if (k === 'subarray') return function (a, b) {
          a = a === undefined ? 0 : (a | 0);
          b = b === undefined ? len : (b | 0);
          return memView(id, size, base + a, Math.max(0, b - a));
        };
        if (k === 'slice') return function (a, b) {
          a = a === undefined ? 0 : (a | 0);
          b = b === undefined ? len : (b | 0);
          var out = new RealUint8(Math.max(0, b - a));
          for (var i = 0; i < out.length; i++) out[i] = __nw_wasm_mem_u8(id, base + a + i);
          return out;
        };
        var n = +k;
        if (k !== '' && n === n && String(n) === String(k)) return __nw_wasm_mem_u8(id, base + n);
        return undefined;
      },
      set: function (t, k, v) {
        if (typeof k === 'string') {
          var n = +k;
          if (k !== '' && n === n && String(n) === String(k)) {
            __nw_wasm_mem_set_u8(id, base + n, v | 0);
            return true;
          }
          t[k] = v;
          return true;
        }
        return true;
      },
      has: function (t, k) { return (typeof k === 'string'); }
    });
  }

  // `new Uint8Array(wasm.memory.buffer, ptr, len)` (wasm-bindgen's idiom) must
  // yield the host-backed view, not throw on a non-ArrayBuffer.
  function NWU8(arg, byteOffset, length) {
    if (arg && typeof arg === 'object' && arg.__nwMemId !== undefined) {
      var off = byteOffset | 0;
      var len = (length === undefined) ? Math.max(0, arg.__nwMemSize - off) : (length | 0);
      return memView(arg.__nwMemId, arg.__nwMemSize, off, len);
    }
    return new RealUint8(arg, byteOffset, length);
  }
  NWU8.prototype = RealUint8.prototype;
  NWU8.from = RealUint8.from; NWU8.of = RealUint8.of;
  globalThis.Uint8Array = NWU8;

  function wasmMemory(id) {
    // Re-read the size each access: wasm memory grows, and the glue re-creates its
    // cached view when byteLength changes.
    return { buffer: { __nwMemId: id, __nwMemSize: __nw_wasm_mem_size(id) } };
  }

  function wasmExports(id) {
    return new Proxy({}, {
      get: function (t, k) {
        if (typeof k !== 'string') return undefined;
        if (k === 'memory') return wasmMemory(id);
        return function (a, b, c, d, e, f) {
          return __nw_wasm_call(id, k, a | 0, b | 0, c | 0, d | 0, e | 0, f | 0);
        };
      },
      has: function (t, k) { return typeof k === 'string'; }
    });
  }

  function wasmFromBytes(bytes) {
    if (bytes instanceof ArrayBuffer) bytes = new RealUint8(bytes);
    var n = bytes && bytes.length ? bytes.length : 0;
    if (!n) return rejected(new Error('WebAssembly: empty module'));
    var blob = __nw_blob_new(n);
    if (blob < 0) return rejected(new Error('WebAssembly: cannot stage bytes'));
    for (var i = 0; i < n; i++) __nw_blob_set(blob, i, bytes[i] | 0);
    var id = __nw_wasm_load(blob);
    if (id < 0) return rejected(new Error('WebAssembly: module failed to load (see console)'));
    return resolved({ instance: { exports: wasmExports(id), __nwId: id }, module: { __nwId: id } });
  }

  function asBytes(src) {
    if (!src) return rejected(new Error('WebAssembly: no source'));
    // Order matters: a Uint8Array has its own arrayBuffer() method, so testing
    // for it first turned every `instantiate(bytes)` into `arrayBuffer()` on the
    // array — which yields an ArrayBuffer whose .length is undefined and the
    // module looked empty ("WebAssembly: empty module" with no other symptom).
    if (src instanceof ArrayBuffer) return resolved(src);
    if (ArrayBuffer.isView && ArrayBuffer.isView(src)) return resolved(src);
    if (src.__nwBytes) return resolved(src.__nwBytes);
    if (src.__nwMemId !== undefined) return resolved(src);   // host-backed view
    if (typeof src.arrayBuffer === 'function') return src.arrayBuffer();
    return resolved(src);
  }

  globalThis.WebAssembly = globalThis.WebAssembly || {
    Module: function (bytes) { this.__nwBytes = bytes; },
    Instance: function (mod, imports) {
      var id = mod && mod.__nwId;
      if (id === undefined) throw new Error('WebAssembly.Instance: not a module');
      this.exports = wasmExports(id);
    },
    compile: function (src) {
      return asBytes(src).then(function (b) { return { __nwBytes: b }; });
    },
    validate: function () { return true; },
    instantiate: function (src, imports) {
      return asBytes(src).then(function (b) { return wasmFromBytes(b); });
    },
    Memory: function (desc) { this.buffer = new ArrayBuffer((desc && desc.initial || 1) * 65536); },
    Table: function (desc) {
      this.length = (desc && desc.initial) || 0;
      this.get = function () { return null; };
      this.set = function () {};
      this.grow = function () { return this.length; };
    },
    Global: function (desc) { this.value = desc && desc.value; },
    RuntimeError: Error, CompileError: Error, LinkError: Error
  };

  // Custom element registry: the site defines its own elements (theme picker,
  // code-copy buttons). We record the definitions so lookups succeed; upgrade
  // callbacks are not run because nothing schedules element reactions.
  globalThis.customElements = {
    __defs: {},
    define: function (name, ctor) {
      this.__defs[String(name)] = ctor;
      // Upgrade what the parser already built: a definition that arrives after
      // the markup (every module script) would otherwise never run.
      try {
        var existing = document.querySelectorAll(String(name));
        for (var i = 0; i < existing.length; i++) upgradeElement(existing[i]);
      } catch (e) {}
    },
    get: function (name) { var d = this.__defs[String(name)]; return typeof d === 'function' ? d : undefined; },
    whenDefined: function (name) { return resolved(this.get(name)); },
    upgrade: function (el) { upgradeSubtree(el); }
  };
  if (!globalThis.CSS) globalThis.CSS = {};
  if (!globalThis.CSS.escape) globalThis.CSS.escape = function (s) {
    return String(s).replace(/[^a-zA-Z0-9_-]/g, function (c) { return '\\' + c; });
  };
  if (!globalThis.CSS.supports) globalThis.CSS.supports = function () { return true; };
  ElementProto.attachShadow = function () {
    var host = this;
    return { host: host, mode: 'open', innerHTML: '',
             appendChild: function (c) { return c; },
             querySelector: function (s) { return host.querySelector(s); },
             querySelectorAll: function (s) { return host.querySelectorAll(s); },
             addEventListener: function () {}, removeEventListener: function () {} };
  };
  ElementProto.getRootNode = function () { return document; };
  ElementProto.animate = function () { return { finished: resolved(undefined), cancel: function () {}, play: function () {}, pause: function () {}, onfinish: null }; };
})();
)NW_SHIM";

}  // namespace nordwind
