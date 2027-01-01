#pragma once

#include "neko/base/status.h"
#include "neko/dom/element.h"
#include "neko/javascript/script_engine.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neko::javascript {

// Opaque per-document binding state (defined in dom_binding.cpp).
struct Impl;

class DomBinder;

// HTML script type attributes and module Content-Type share these essence names.
bool IsJavaScriptMimeTypeEssence(std::string_view value);

// A single transport exchange for fetch(), XMLHttpRequest or module scripts.
// The binding validates each redirect, selects credentials per origin and
// constructs Origin itself. The host must not follow redirects on its own.
struct FetchRequest
{
  std::string url;
  std::string method = "GET";
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  bool send_credentials = false;
};

// The result of a JS fetch(): a minimal subset of the network response, kept
// here so the javascript layer does not depend on the network types.
struct FetchResponse
{
  int status = 0;
  std::string status_text;
  std::string final_url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  bool redirected = false;
  bool cors = false;
};

// Laid-out geometry of an element (border box origin/size in document
// coordinates, css px) plus its padding-box size and border widths.  Computed
// from the layout tree by the browser layer.
struct ElementGeometry
{
  double x = 0;
  double y = 0;
  double width = 0;
  double height = 0;
  double client_width = 0;
  double client_height = 0;
  double border_top = 0;
  double border_left = 0;
};

// Metadata of one IndexedDB object store (name + key configuration).
struct IdbStoreMeta
{
  std::string name;
  std::string key_path; // empty = out-of-line keys
  bool auto_increment = false;
};

// Optional browser Web APIs exposed to page scripts (Phase 8 M3 subset:
// window.localStorage + window.fetch).  Callbacks keep the binder decoupled
// from the storage/network implementations; the browser layer wires them
// (see browser::RunPageScripts).
struct PageApis
{
  // Optional embedder override. By default relative URLs follow the binder's
  // live document URL. Resolve a reference against the page base to an absolute
  // URL including its fragment, or returns empty when it cannot be parsed.
  // The binder removes fragments before handing a URL to fetch or XHR.
  // Without location_href or resolve_url, a standalone native embedder
  // resolves relative requests itself. Basic response filtering still applies.
  std::function<std::string(const std::string&)> resolve_url;

  // window.localStorage (per-origin; the caller scopes keys by origin).
  std::function<std::optional<std::string>(std::string_view)> storage_get;
  std::function<void(std::string_view, std::string_view)> storage_set;
  std::function<bool(std::string_view)> storage_remove;
  std::function<void()> storage_clear;
  std::function<std::vector<std::string>()> storage_keys;

  // window.sessionStorage (per top-level browsing context = tab; the caller
  // scopes keys by origin).  When unset the binder falls back to a
  // document-lifetime map, which is not spec-correct across navigations;
  // the browser layer always provides the tab-scoped store (ADR: storage
  // wiring in browser::RunPageScripts).
  std::function<std::optional<std::string>(std::string_view)> session_storage_get;
  std::function<void(std::string_view, std::string_view)> session_storage_set;
  std::function<bool(std::string_view)> session_storage_remove;
  std::function<void()> session_storage_clear;
  std::function<std::vector<std::string>()> session_storage_keys;

  // Preferred transport. Return raw response fields, even on HTTP errors.
  std::function<base::Result<FetchResponse>(const FetchRequest&)> request;

  // Optional executor for asynchronous XHR. With this set, copies of |request|
  // may run concurrently and outlive the binder. The host must keep their
  // dependencies alive. Return a pool-backed future whose destruction never
  // waits for the task (abort, reopen and page teardown discard the future).
  std::function<std::future<base::Result<FetchResponse>>(
      std::function<base::Result<FetchResponse>()>)>
      submit_xhr;

  // Legacy standalone embedder hooks. These hosts own their cookie policy.
  // window.fetch: performs the request for the (absolute) URL string; an Err
  // result rejects the returned promise (network error).  |extra_headers|
  // is sent verbatim (the binder injects the CORS Origin header here).
  std::function<base::Result<FetchResponse>(
      const std::string&, const std::vector<std::pair<std::string, std::string>>&)>
      fetch;

  // XMLHttpRequest transport: performs |method| against the absolute |url|
  // sending |request_headers| and |body|.  Network failures return Err;
  // HTTP error statuses come back as a normal FetchResponse for the caller
  // to expose via .status.  Wired by the browser layer from its network
  // stack (same cookie path as other subresources).
  std::function<base::Result<FetchResponse>(
      const std::string& url,
      const std::string& method,
      const std::vector<std::pair<std::string, std::string>>& request_headers,
      const std::string& body)>
      xhr_request;

  // WebSocket: create a WebSocket connection to |url| with optional |protocols|.
  // Returns a handle (positive int) on success or 0 on failure. The browser
  // layer manages the connection lifecycle and delivers events via callbacks.
  std::function<int(const std::string& url, const std::vector<std::string>& protocols)>
      websocket_create;
  std::function<void(int handle, const std::string& data)> websocket_send_text;
  std::function<void(int handle, const std::vector<uint8_t>& data)> websocket_send_binary;
  std::function<void(int handle, uint16_t code, const std::string& reason)> websocket_close;

  // document.cookie for the current document. The setter receives one
  // Set-Cookie-style assignment and returns no value.
  std::function<std::string()> cookie_get;
  std::function<void(std::string_view)> cookie_set;

  // window.location.  |location_href| returns the current document URL (used
  // for the read-only parts of location and for resolving relative targets);
  // |navigate| requests navigation to an absolute URL (location.href
  // assignment, assign(), replace()); |reload| requests a reload of the
  // current document.  When a navigation is requested the browser layer acts
  // on it after the synchronous script run (see browser::RunPageScripts), so
  // these never recurse into the network stack mid-script.
  std::function<std::string()> location_href;
  std::function<void(const std::string&)> navigate;
  std::function<void()> reload;

  // HTMLFormElement.submit() / requestSubmit().  |form| and |submitter| point
  // into the page's document; |request_submit| is true for requestSubmit()
  // (fire the submit event and run interactive validation) and false for
  // submit() (no event, no validation, no submitter).  The browser layer
  // records the request and runs the submission algorithm after the current
  // script run instead of navigating mid-script.  When the callback is absent
  // (a standalone binder, e.g. a JS unit test) requestSubmit falls back to the
  // local validation + submit-event sequence and submit() is a no-op.
  std::function<void(dom::Element&, dom::Element*, bool)> form_submit;

  // window.history (script-visible session history).  |history_push| records a
  // new entry for the resolved absolute URL (or the current URL when empty);
  // |history_replace| replaces the current entry.  |history_length| reports the
  // entry count; |history_go| traverses by a delta relative to the current
  // index (the browser layer navigates to and reloads the target URL — no SPA
  // no-reload traversal). The binder owns the current structured state. An
  // embedder can optionally seed it once with JSON via |history_state_get|
  // and request a best-effort JSON mirror via |history_state_set|. An empty
  // mirror denotes an unavailable JSON representation.
  std::function<void(const std::string&)> history_push;
  std::function<void(const std::string&)> history_replace;
  std::function<int64_t()> history_length;
  std::function<void(int)> history_go;
  std::function<std::string()> history_state_get;
  std::function<void(std::string)> history_state_set;

  // Synchronous style/layout barrier for script reads. Runs on the script
  // thread under the page's DOM lock. Do not run scripts from this callback.
  // The roots are borrowed for the call; full refresh ignores them.
  std::function<void(bool full, const std::vector<const dom::Element*>& roots)> flush_layout;

  // window.getComputedStyle(element): serialized computed style of an element
  // (property -> resolved px value, kebab-case keys).  Wired by the browser
  // layer from the renderer's style engine; when absent, getComputedStyle
  // returns a read-only declaration with empty values. The optional
  // layout_version allows consecutive reads to share one serialization.
  std::function<std::map<std::string, std::string>(const dom::Element*)> computed_style;
  std::function<std::uint64_t()> layout_version;

  // Element layout geometry (getBoundingClientRect / offsetWidth / offsetTop
  // etc).  Wired by the browser layer from the renderer's layout tree; when
  // absent (or for elements with no laid-out box) the geometry getters report
  // 0 / the zero rect.
  std::function<std::optional<ElementGeometry>(const dom::Element&)> element_geometry;

  // HTMLMediaElement (video) controls.  Wired by the browser layer from the
  // renderer's video playback state; when absent, the media properties
  // report defaults (NaN duration, paused = true).
  std::function<void(const dom::Element&)> video_play;
  std::function<void(const dom::Element&)> video_pause;
  std::function<void(const dom::Element&, double)> video_seek;
  std::function<std::optional<double>(const dom::Element&)> video_duration;
  std::function<std::optional<double>(const dom::Element&)> video_current_time;
  std::function<bool(const dom::Element&)> video_paused;

  // Media Source Extensions: attach decoded segments to the <video>/<audio>
  // element currently playing |object_url| (the URL.createObjectURL result
  // derived from a MediaSource).  |data| is one appended segment (init or
  // media segment); the browser layer decodes what it can and paints the
  // first frame.  Returns 2 when frames were decoded and attached (the JS
  // layer then fires loadedmetadata/canplay on the element), 1 when the
  // data was buffered but no frames decoded yet, 0 when no element is
  // bound to the URL.
  std::function<int(const std::string& object_url, std::string_view data)> mse_append;

  // HTMLCanvasElement 2D backing store. The JavaScript layer owns the 2D
  // context state; the renderer owns and paints the actual RGBA pixels.
  std::function<void(
      const dom::Element&, double, double, double, double, std::array<std::uint8_t, 4>)>
      canvas_fill_rect;

  // document.styleSheets (CSSOM subset).  Author sheets are the document's
  // <style> elements (in document order) followed by any external <link
  // rel=stylesheet> sheets.  |stylesheet_count| is the total; |stylesheet_href|
  // returns the sheet's href ("" for inline sheets); |stylesheet_text| returns
  // the serialized CSS text; |stylesheet_replace| parses |text|, re-applies the
  // cascade, and returns std::nullopt on success or an error message on
  // failure (external sheets are read-only and return an error).
  std::function<std::size_t()> stylesheet_count;
  std::function<std::string(std::size_t)> stylesheet_href;
  std::function<std::string(std::size_t)> stylesheet_text;
  std::function<std::optional<std::string>(std::size_t, const std::string&)> stylesheet_replace;

  // Page scroll state (window.scrollX/scrollY, pageXOffset/pageYOffset and the
  // document scrolling element's scrollTop/scrollLeft).  |scroll_offset| returns
  // the current (scrollX, scrollY) in css px; |scroll_to| performs a script-
  // requested scroll to (x, y).  Only the vertical axis is live (the horizontal
  // scrollbar is disabled); x is always reported as 0.  Absent callbacks mean
  // the page reports 0 / scrolls are no-ops.
  std::function<std::pair<double, double>()> scroll_offset;
  std::function<void(double, double)> scroll_to;

  // Window viewport in CSS pixels and the device pixel ratio.
  // |viewport_size| reports the *layout* viewport (the renderer lays the page
  // out at window_size / page_zoom, so a zoomed-in page reports fewer CSS
  // pixels — the same thing browsers expose); |device_pixel_ratio| is the
  // window's DPR (zoom does not change it).  When unset, the binder reports the
  // engine default 800x600@1x.
  std::function<std::pair<int, int>()> viewport_size;
  std::function<double()> device_pixel_ratio;

  // window.indexedDB (per-origin; the caller scopes everything by origin).
  // Records travel as JSON text (the structured-clone subset); keys are JSON
  // numbers or strings.  Errors carry an "IDB:<ExceptionName>:" prefix.
  std::function<base::Result<int64_t>(std::string_view db)> idb_current_version;
  std::function<base::Result<int64_t>(std::string_view db)> idb_create_db;
  std::function<base::Result<void>(std::string_view db, int64_t version)> idb_set_version;
  std::function<base::Result<void>(std::string_view db)> idb_delete_db;
  std::function<base::Result<std::vector<IdbStoreMeta>>(std::string_view db)> idb_store_names;
  std::function<base::Result<void>(
      std::string_view db, std::string_view store, std::string_view key_path, bool auto_increment)>
      idb_create_store;
  std::function<base::Result<void>(std::string_view db, std::string_view store)> idb_delete_store;
  std::function<base::Result<std::string>(std::string_view db,
                                          std::string_view store,
                                          std::optional<std::string> key,
                                          std::string value)>
      idb_add;
  std::function<base::Result<std::string>(std::string_view db,
                                          std::string_view store,
                                          std::optional<std::string> key,
                                          std::string value)>
      idb_put;
  std::function<base::Result<std::optional<std::string>>(
      std::string_view db, std::string_view store, std::string key)>
      idb_get;
  std::function<base::Result<void>(std::string_view db, std::string_view store, std::string key)>
      idb_delete;
  std::function<base::Result<void>(std::string_view db, std::string_view store)> idb_clear;
  std::function<base::Result<int64_t>(std::string_view db, std::string_view store)> idb_count;
  std::function<base::Result<std::vector<std::string>>(std::string_view db, std::string_view store)>
      idb_get_all;

  // Focus (WHATWG HTML §6.6).  The focused element is owned by the browser
  // layer (the tab's focus controller), so script focus() goes through the
  // same focusing steps as clicks, Tab and autofocus:
  //   * |focus_element| runs the focusing steps for the element, making it the
  //     document's focused element when it is a focusable area connected to
  //     the document, and returns whether it is now focused (false = not
  //     focusable or detached: the call is a no-op).  It must NOT dispatch
  //     the focus events: the binder runs the UI Events sequence itself
  //     through DomBinder::PerformFocusUpdate, so the events fire in the
  //     realm that called focus().
  //   * |blur_element| clears the focus when the element is the focused one
  //     and returns whether it did (false = it was not focused: no-op).
  //   * |active_element| reports the document's focused element (nullptr when
  //     nothing is focused).  document.activeElement falls back to <body>
  //     itself, per HTML §6.6.2.
  //   * |has_focus| reports whether this document's tab is the browser's
  //     active tab.  This is an approximation of window focus: OS/GUI window
  //     activation is not modelled (see Document.hasFocus()).
  // When the browser layer does not wire them (a standalone binder with no
  // browsing context, or the headless CLI's page loader), focus()/blur() are
  // no-ops, activeElement reports <body> and hasFocus() reports false.
  std::function<bool(dom::Element&)> focus_element;
  std::function<bool(dom::Element&)> blur_element;
  std::function<dom::Element*()> active_element;
  std::function<bool()> has_focus;

  // Runs a <script> element that became connected through a DOM API
  // (appendChild/insertBefore/replaceChild/insertAdjacentElement/..., or a
  // detached subtree containing it being appended): WHATWG HTML §4.12.1
  // "prepare the script element".  |binder| is the document's binder (the
  // callback runs with it re-entrantly, during the insertion call), so the
  // implementation can evaluate code and dispatch the element's load/error
  // events through the same runtime.
  //
  // The binder owns the "already started" bookkeeping: it calls this once per
  // element, never for parser-created scripts, and never for scripts inserted
  // by innerHTML/insertAdjacentHTML fragment parsing.  The browser layer wires
  // it to its script fetch + evaluate path (browser::RunPageScripts).  When
  // absent (a standalone binder) dynamically inserted scripts are inert.
  std::function<void(DomBinder&, dom::Element&)> execute_script_element;
};

// Binds a DOM document into a JavaScript runtime, exposing a practical subset
// of the DOM APIs (Web IDL-inspired) plus a minimal event loop.
//
// This is Phase 8 M2 (DOM bindings / page <script> execution).  The supported
// surface:
//
//   globals:    document, window, setTimeout, clearTimeout, setInterval,
//               clearInterval, addEventListener, removeEventListener,
//               dispatchEvent (window aliases), navigator, screen, Event,
//               requestAnimationFrame/cancelAnimationFrame, getComputedStyle,
//               scrollTo/scrollBy, history, performance, plus the DOM
//               interface constructors Node, Element, HTMLElement, Document,
//               Text, Comment, DocumentFragment, CSSStyleDeclaration
//               (whose .prototype is the live wrapper prototype, so `x
//               instanceof Element` and prototype extension work; constructing
//               them directly throws "Illegal constructor")
//   window:     navigator, screen, innerWidth/innerHeight/devicePixelRatio
//               (engine-default viewport 800x600@1x; real window-size wiring
//               is future work), location, localStorage, fetch, history,
//               performance.now(), requestAnimationFrame, indexedDB
//               (versioned databases, object stores with key path /
//               auto-increment, add/put/get/delete/clear/count/getAll via
//               transactions and IDBRequest-style objects with onsuccess/
//               onerror handlers fired from microtasks; no cursors/indexes)
//   navigator:  userAgent (same string the network stack sends), platform,
//               language/languages ("en-US" defaults), onLine, cookieEnabled,
//               hardwareConcurrency, vendor
//   screen:     width/height/availWidth/availHeight (800x600),
//               colorDepth/pixelDepth (24)
//   Document:   documentElement, body, head, readyState ("complete"),
//               title (get/set), getElementById, querySelector(All),
//               getElementsByTagName(All), getElementsByClassName,
//               createElement, createElementNS, createTextNode,
//               createDocumentFragment, createComment, URL, baseURI,
//               documentURI, characterSet, contentType, referrer,
//               createRange, forms/images/links/scripts (collections)
//   Range:      new Range() and document.createRange(); startContainer/
//               startOffset/endContainer/endOffset/collapsed/
//               commonAncestorContainer; setStart/setEnd and the
//               *Before/*After helpers, collapse, selectNode,
//               selectNodeContents, cloneRange, cloneContents,
//               extractContents, deleteContents, insertNode,
//               surroundContents, compareBoundaryPoints (all four modes),
//               comparePoint, isPointInRange, intersectsNode and toString.
//               Boundary offsets are UTF-16 code units for character data and
//               child counts otherwise.  NOT IMPLEMENTED: range geometry
//               (getBoundingClientRect/getClientRects throw NotSupportedError:
//               they need the layout tree) and live-range mutation adjustment
//               (the DOM has no document back-pointer/mutation hook, so a
//               range is a static snapshot; see range_binding.cpp).
//   Selection: window.getSelection()/document.getSelection() (one Selection per
//               document, shared by both entry points; null for a document
//               without a browsing context); anchorNode/anchorOffset/
//               focusNode/focusOffset/isCollapsed/rangeCount/type; getRangeAt,
//               addRange, removeRange, removeAllRanges/empty, collapse,
//               collapseToStart/collapseToEnd, extend, setBaseAndExtent,
//               selectAllChildren, deleteFromDocument, containsNode and the
//               stringifier; a synchronously dispatched non-bubbling
//               "selectionchange" event at the document.  The selection stores
//               anchor/focus boundary points and builds Range objects on
//               demand, so getRangeAt(0) reads the current selection but range
//               identity/liveness is not provided (the engine's Range has no
//               live adjustment; see selection_binding.cpp).  NOT IMPLEMENTED:
//               text-control (<input>/<textarea>) selections through
//               getSelection, Selection.direction, modify(), getComposedRanges,
//               and selectstart.
//   Node:       nodeType, nodeName, textContent (get/set), parentNode,
//               parentElement, firstChild, lastChild, childNodes,
//               nextSibling, previousSibling, ownerDocument, isConnected,
//               appendChild, append, replaceChildren, insertBefore,
//               replaceChild, removeChild, hasChildNodes, cloneNode,
//               contains, normalize, addEventListener, removeEventListener,
//               dispatchEvent
//   Element:    tagName, id (get/set), className (get/set), classList,
//               dataset, attributes, getAttribute/setAttribute/removeAttribute/
//               hasAttribute, children, firstElementChild, lastElementChild,
//               nextElementSibling, previousElementSibling, querySelector(All),
//               getElementsByTagName, getElementsByClassName, matches, closest,
//               remove, innerHTML (get/set), outerHTML, style
//               (CSSStyleDeclaration), hidden/title/lang, tabIndex/inert,
//               layout geometry
//               (getBoundingClientRect / offsetWidth/Height/Left/Top /
//               offsetParent / clientWidth/Height/Top/Left, backed by the
//               browser layer's layout tree via PageApis::element_geometry),
//               scrollTop/scrollLeft (get/set, documentElement/body) and
//               scrollWidth/scrollHeight
//   Form/links: input/textarea/select/option value/checked/type/placeholder/
//               disabled/name; form.submit()/requestSubmit() (the browser
//               layer performs the submission after the script run);
//               a.href (resolved absolute)/target/rel;
//               img.src (resolved)/currentSrc/alt/width/height/
//               naturalWidth/naturalHeight/complete
//   details:    HTMLDetailsElement.open (get/set, reflects the `open` content
//               attribute; changing it fires the non-bubbling toggle event).
//   Style:      setProperty/getPropertyValue/removeProperty plus direct
//               accessors for a documented subset of properties
//   Events:     new Event(type, {bubbles, cancelable}) with type/target/
//               currentTarget/bubbles/cancelable/defaultPrevented/eventPhase/
//               timeStamp/isTrusted and preventDefault/stopPropagation/
//               stopImmediatePropagation/composedPath; addEventListener
//               options {capture, once}; full capture -> target -> bubble
//               propagation; dispatchEvent returns false when canceled.
//               Plain {type: ...} objects remain accepted by dispatchEvent as
//               a non-bubbling shortcut.  Browser-dispatched pointer events
//               (mousedown/mouseup/click) carry MouseEvent fields
//               (clientX/clientY/button); keyboard events expose the legacy
//               keyCode; wheel events carry deltaY; focus/blur and input
//               events are dispatched by the browser layer; element global
//               event handler attributes work both as IDL assignments
//               (element.onclick = fn) and content attributes (on*="code").
//
// append/replaceChildren accept node arguments (DOM spec converts string
// arguments to text nodes; that is a documented limitation here).
//
// NOT implemented (documented limitation): property getters beyond the above,
// event default actions for the browser's built-in behaviors, async script
// loading (async/defer), module scripts, full CSSOM (document.styleSheets is a
// subset: inline sheets are re-appliable, external sheets read-only), and
// computed styles for properties the style engine does not track.  Live
// collections (childNodes/children/getElementsBy*/forms/images/links/scripts)
// ARE spec-live (re-queried on DOM mutation); querySelectorAll stays a static
// snapshot.  Element scroll geometry is only modelled for documentElement/body
// (scrollTop/scrollLeft read+write, scrollWidth/scrollHeight); getBoundingClientRect
// is in document coordinates (not scroll-adjusted) and offsetParent is always
// <body>.
//
// Ownership and lifetime:
//   * The binder owns its own ScriptEngine (one runtime per document).
//   * |document| must outlive the binder.  Typically a binder is created per
//     page load and destroyed together with the document.
//   * Node wrappers keep their underlying C++ node reachable for as long as
//     the binder lives: nodes removed from the tree are retained (not freed)
//     until the binder is destroyed, so JS can re-insert them safely.
//   * Elements created via createElement/createTextNode are owned by the
//     binder until appended into the document.
//
// Threading: thread-confined, like ScriptEngine.  Use a binder from one
// thread at a time.
class DomBinder
{
public:
  explicit DomBinder(dom::Document& document);
  // Constructs a binder with optional browser Web APIs (localStorage/fetch)
  // installed as globals when the corresponding callbacks are provided.
  DomBinder(dom::Document& document, const PageApis& apis);
  ~DomBinder();

  DomBinder(const DomBinder&) = delete;
  DomBinder& operator=(const DomBinder&) = delete;

  // Evaluates a script in the page's global scope (used for <script>
  // execution).  Syntax errors surface as Error::Parse; runtime errors as
  // Error::Javascript.
  base::Result<ScriptValue> Evaluate(std::string_view source, std::string_view filename = "script");

  // Evaluates |source| as an ES module named |url| (<script type="module">).
  // |url| anchors relative import specifiers and becomes import.meta.url;
  // static imports load through the page's network path.  Module code runs
  // in its own top-level scope (not the global object) and document.
  // currentScript is null while it executes.
  base::Result<ScriptValue> EvaluateModule(std::string_view source, std::string_view url);

  // Loads an external entry using the same checks as imported JS modules.
  // The response body is UTF-8 source. Use final_url as the module base.
  base::Result<FetchResponse> FetchModuleScript(const std::string& url,
                                                bool include_credentials = false);

  // Redirects console output from page scripts.  Default: dropped.
  void SetConsoleSink(ScriptEngine::ConsoleSink sink);

  // Installs an import-map specifier resolver (first stage of module
  // specifier normalization).  See ScriptEngine::SetModuleSpecifierResolver.
  void SetModuleSpecifierResolver(ScriptEngine::SpecifierResolver resolver);

  // ---- Event loop ---------------------------------------------------------
  // Runs every timer whose deadline has passed (setTimeout/setInterval).
  // Returns the number of timers executed.
  // What one pump turn spent its time on, and how many items it ran.  The
  // definition lives in this layer (not the browser layer) to keep the
  // dependency direction browser -> javascript; the browser reporter folds it in.
  // The segments partition the turn: each millisecond is attributed to one of
  // them, so the parts add up to the turn and nothing hides in "other".
  struct TurnBreakdown
  {
    long long timers_ms = 0;
    std::size_t timers = 0; // due setTimeout/setInterval
    long long jobs_ms = 0;
    std::size_t job_rounds = 0; // promise continuations
    long long xhr_ms = 0;
    std::size_t xhr = 0; // queued XMLHttpRequest deliveries
    long long raf_ms = 0;
    std::size_t raf = 0; // requestAnimationFrame callbacks
    long long ports_ms = 0;
    std::size_t ports = 0; // MessagePort tasks
    long long websockets_ms = 0;
    std::size_t websockets = 0; // WebSocket events
  };

  // Runs the due work once.  |breakdown|, when given, is reset and filled with
  // what this single turn spent its time on -- the attribution a long pump turn
  // needs (a 4 s turn tells you nothing until you know which segment owns it).
  int RunPendingTimers(TurnBreakdown* breakdown = nullptr);

  // How many requestAnimationFrame callbacks one pump turn may serve; the rest
  // stay queued for the next turn.  0 means "no limit" (the pre-budget
  // behaviour).
  //
  // Why a budget: a browser runs every callback registered before the frame in
  // that frame, so a page with 38 queued callbacks blocks until all of them
  // finish -- measured at 0.8-4 s on a real site (see
  // docs/development/perf-baselines.md).  The engine's pump is a generic work
  // turn (timers, promise jobs, completions and rAF together), so bounding rAF
  // work per turn keeps one turn from monopolising the worker.  Deferring a
  // callback to the next turn is a documented approximation of the frame model.
  //
  // Default: unlimited.  A/B measurement showed the budget cutting the longest
  // turn (median 1128 -> 793 ms at a limit of two) while sometimes doubling the
  // summed turn time -- the callbacks each still run once, but interleaving makes
  // the page recompute layout between batches.  The trade is only worth taking if
  // frames actually advance, which the GUI steady-state harness measures; the
  // default stays off until it says otherwise.
  static constexpr std::size_t kUnlimitedRafPerTurn = 0;
  void SetRafPerTurnLimit(std::size_t limit);
  std::size_t raf_per_turn_limit() const;

  // Wall-clock budget for the callbacks of one turn (0 = unlimited).  A page's
  // animation callback can cost tens of milliseconds (bilibili.com's carousel
  // measured 25 ms in a release build, 82 ms in Debug); with the interactive
  // pump running the whole queue, one turn took up to 1.9 s and every scroll or
  // click queued behind it.  The budget stops taking callbacks once the turn has
  // spent it and leaves the rest queued, in order, for the next turn -- the same
  // deferral SetRafPerTurnLimit documents, but measured in time instead of
  // count so a slow machine degrades the same way a fast one does.
  void SetTurnBudgetMs(int budget_ms);
  int turn_budget_ms() const;

  // The next wake-up deadline (immediate for queued resource completions).
  [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> NextTimerDeadline() const;

  // Earliest deadline among ONE-SHOT timers only (repeating intervals
  // excluded): bootstrap fallbacks (setTimeout at +2.5 s) must hold the
  // settle pass open, while a repeating poller must not.
  [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
  NextOneShotTimerDeadline() const;

  // Dispatches a synthetic event of |type| to |element|; registered listeners
  // run synchronously (no bubbling).  No default action is defined for any
  // event type.
  void DispatchEvent(dom::Element& element, std::string_view type);

  // Dispatches a non-bubbling synthetic event of |type| to |element|
  // (listeners and the element's on<type> handler/IDL property fire; ancestors
  // do not).  Used for the image "load"/"error" events browsers fire from
  // their network layer.
  void DispatchNonBubblingEvent(dom::Element& element, std::string_view type);

  // External script handlers may be registered just after insertion. Deliver
  // the completion on a later turn of this document's event loop.
  void QueueScriptCompletion(dom::Element& script, bool success);

  // Recomputes every live IntersectionObserver of this binder.  Browsers
  // re-evaluate intersections on scroll and as layout changes; the browser
  // layer calls this from its scroll handlers and timer pump, which is what
  // activates lazy-loading wiring on real pages.  Returns true when any
  // observer was live.
  bool RefreshIntersectionObservers();

  // Recomputes every live ResizeObserver of this binder (size changes are
  // picked up from the layout geometry on refresh, like intersections).
  bool RefreshResizeObservers();

  // Dispatches a user-interaction event (e.g. "click", "submit", "keydown")
  // to |element| with full capture -> target -> bubble propagation and
  // cancelable=true.  Returns true when the event was NOT canceled (no
  // listener called preventDefault), so the caller knows to run the event's
  // default action (link navigation, form submission).
  bool DispatchCancelableEvent(dom::Element& element, std::string_view type);

  // Dispatches a cancelable keyboard event (keydown/keyup) to |element| with
  // the UI Events key/code strings.  Returns true when NOT canceled.
  bool DispatchKeyboardEvent(dom::Element& element,
                             std::string_view type,
                             std::string_view key,
                             std::string_view code);

  // Dispatches a cancelable pointer event (mousedown/mouseup/click) to
  // |element| with client coordinates and the mouse button.  Returns true
  // when NOT canceled.
  bool DispatchMouseEvent(
      dom::Element& element, std::string_view type, double client_x, double client_y, int button);

  // Dispatches a cancelable wheel event to |element| with the vertical scroll
  // delta (px).  Returns true when NOT canceled.
  bool DispatchWheelEvent(dom::Element& element, std::string_view type, double delta_y);

  // Dispatches a focus-family event to |element| (fires listeners and the
  // element's onfocus/onblur/onfocusin/onfocusout handler).  "focus"/"blur"
  // do not bubble; "focusin"/"focusout" do (UI Events §3.3.4).
  void DispatchFocusEvent(dom::Element& element, std::string_view type);

  // Runs the focus event sequence for a focus change from |previous| to
  // |next| (UI Events §3.3.2): blur on |previous|, focusout on |previous|,
  // focus on |next|, focusin on |next|.  |previous|/|next| may be null (focus
  // was cleared / there was no previous target).  The browser's focus
  // controller calls this from the one shared focus path, so clicks, Tab,
  // script focus() and autofocus produce the same sequence.
  void PerformFocusUpdate(dom::Element* previous, dom::Element* next);

  // Dispatches a bubbling "input" event to |element| after a text control's
  // value changed (fires listeners and the element's oninput handler).
  void DispatchInputEvent(dom::Element& element);

  // Constraint validation state shared with the browser's form-submission
  // path (html::form_validation owns the rules; this binder owns the
  // per-element setCustomValidity messages and the invalid event).
  //
  // The custom validity error message last set with setCustomValidity (empty
  // when none).
  std::string CustomValidityMessage(const dom::Element& element) const;
  void SetCustomValidity(dom::Element& element, std::string message);
  // Dispatches the cancelable, non-bubbling "invalid" event (WHATWG HTML
  // §4.10.21.3).
  void DispatchInvalidEvent(dom::Element& element);
  // The associated controls of |form| whose validity state is false, in tree
  // order.  Uses html::FormControls + ValidateControl and the per-element
  // custom messages above.
  std::vector<dom::Element*> InvalidFormControls(dom::Element& form) const;

  // Returns whether any JS DOM mutation has run since the last time this was
  // called (or since the binder was created), clearing the flag.  The browser
  // layer uses it after dispatching user-interaction events to decide whether
  // to re-run the style cascade/layout so event-handler DOM changes appear.
  // Monotonic DOM mutation counter.  Non-consuming: it keeps increasing while
  // TakeDomDirty()/TakeStyleDirty() drain the flags, so a caller can tell
  // "nothing has changed since I last looked" without taking the batch away
  // from the browser layer.  Used by the headless settle loop.
  std::uint64_t DomMutationVersion() const;

  bool TakeDomDirty();

  // Like TakeDomDirty, but only for mutations that can change the cascade
  // (classes, style, structural edits, non-media attributes).  Media-loading
  // attributes (img.src and friends) report through TakeDomDirty only: they
  // need the late-fetch pass, not a full restyle.
  bool TakeStyleDirty();

  // What a style-relevant mutation batch needs: the full ApplyStyles path
  // (conservative mutations -- node tree edits, text edits, geometry
  // attributes), or a scoped restyle of |roots| (attribute-only batches the
  // cascade can resolve locally).  Consumes the batch; TakeStyleDirty()
  // consumes it too, so use one or the other per batch.
  struct StyleDirtyScope
  {
    bool dirty = false;
    bool full_restyle = false;
    std::vector<const dom::Element*> roots;
    bool already_applied = false; // script read forced this restyle
  };
  StyleDirtyScope TakeStyleDirtyScope();

  // Dispatches a synthetic document-level event (e.g. "DOMContentLoaded",
  // "load") to listeners registered on the document — which is where
  // window-level listeners are stored.  RunPageScripts calls this after the
  // page's scripts have run.
  void DispatchDocumentEvent(std::string_view type);

  // Notifies the binder that the viewport's media state changed (e.g. the
  // window resized).  Registered window.matchMedia listeners are re-evaluated
  // and a synthetic "change" Event is fired on any MediaQueryList whose
  // matches flipped.  The browser layer calls this from the GUI resize path.
  void NotifyMediaChanged();

  // Sets the <script> element whose body is currently executing (WHATWG HTML
  // §4.12.1).  The document.currentScript getter returns it while set, and
  // null otherwise.  RunPageScripts sets it immediately before evaluating a
  // script body and clears it afterwards; callers must always clear it (a
  // script element left set would leak into later timers/events).
  void SetCurrentScript(dom::Element* element);

  // The element document.currentScript reports right now (null outside classic
  // script execution).  Used to save/restore the value when a dynamically
  // inserted script runs re-entrantly inside another script.
  [[nodiscard]] dom::Element* CurrentScript() const;

  // Underlying engine (for tests and integration).
  ScriptEngine& engine();
  [[nodiscard]] dom::Document& document() const;

private:
  std::unique_ptr<Impl> impl_;
};

} // namespace neko::javascript
