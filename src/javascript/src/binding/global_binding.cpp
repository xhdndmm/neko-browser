// neko::javascript DOM bindings — window/global-object family.
//
// Part of the dom_binding split (see binding/binding_internal.h): timers
// (setTimeout/setInterval), window-level event listener entry points,
// requestAnimationFrame, location, history, performance, screen/navigator
// helpers, matchMedia and getComputedStyle.

#include "neko/security/origin.h"
#include "neko/security/random.h"
#include "neko/url/url.h"

#include "binding_internal.h"

#include <algorithm>
#include <array>
#include <quickjs.h>
#include <span>
#include <string>
#include <string_view>

namespace neko::javascript {
void DefineGeneratedGlobalBindingRegistry(JSContext* ctx, JSValue registry);
void DefineGeneratedGlobalBindingList(JSContext* ctx, JSValue list);

namespace {

constexpr const char* kCustomElementDefinitions = "__neko_definitions__";
constexpr const char* kCustomElementPending = "__neko_pending__";

bool IsValidCustomElementName(std::string_view name)
{
  if (name.empty() || name.find('-') == std::string_view::npos) {
    return false;
  }
  for (const char raw_ch : name) {
    const auto ch = static_cast<unsigned char>(raw_ch);
    if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
        ch == '_') {
      continue;
    }
    return false;
  }
  return name != "annotation-xml" && name != "color-profile" && name != "font-face" &&
         name != "font-face-src" && name != "font-face-uri" && name != "font-face-format" &&
         name != "font-face-name" && name != "missing-glyph";
}

JSValue CustomElementsDefine(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "customElements.define requires a name and constructor");
  }
  bool ok = false;
  const std::string name = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  if (!IsValidCustomElementName(name)) {
    return ThrowDomException(ctx, "SyntaxError", "invalid custom element name");
  }
  if (!JS_IsFunction(ctx, argv[1])) {
    return JS_ThrowTypeError(ctx, "custom element constructor must be callable");
  }

  JSValue definitions = JS_GetPropertyStr(ctx, this_val, kCustomElementDefinitions);
  JSValue existing = JS_GetPropertyStr(ctx, definitions, name.c_str());
  const bool already_defined = !JS_IsUndefined(existing);
  JS_FreeValue(ctx, existing);
  if (already_defined) {
    JS_FreeValue(ctx, definitions);
    return ThrowDomException(ctx, "NotSupportedError", "custom element name is already defined");
  }
  JS_SetPropertyStr(ctx, definitions, name.c_str(), JS_DupValue(ctx, argv[1]));
  JS_FreeValue(ctx, definitions);

  JSValue pending = JS_GetPropertyStr(ctx, this_val, kCustomElementPending);
  JSValue record = JS_GetPropertyStr(ctx, pending, name.c_str());
  if (!JS_IsUndefined(record)) {
    JSValue resolve = JS_GetPropertyStr(ctx, record, "resolve");
    JSValue result = JS_Call(ctx, resolve, JS_UNDEFINED, 0, nullptr);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, resolve);
    JS_SetPropertyStr(ctx, pending, name.c_str(), JS_UNDEFINED);
  }
  JS_FreeValue(ctx, record);
  JS_FreeValue(ctx, pending);
  return JS_UNDEFINED;
}

JSValue CustomElementsGet(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  if (argc < 1) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string name = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  JSValue definitions = JS_GetPropertyStr(ctx, this_val, kCustomElementDefinitions);
  JSValue constructor = JS_GetPropertyStr(ctx, definitions, name.c_str());
  JS_FreeValue(ctx, definitions);
  return constructor;
}

JSValue
CustomElementsWhenDefined(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  bool ok = false;
  const std::string name = argc > 0 ? ArgString(ctx, argv[0], &ok) : std::string();
  if (!ok) {
    return JS_EXCEPTION;
  }
  if (!IsValidCustomElementName(name)) {
    return ThrowDomException(ctx, "SyntaxError", "invalid custom element name");
  }

  JSValue definitions = JS_GetPropertyStr(ctx, this_val, kCustomElementDefinitions);
  JSValue constructor = JS_GetPropertyStr(ctx, definitions, name.c_str());
  JS_FreeValue(ctx, definitions);
  if (!JS_IsUndefined(constructor)) {
    JS_FreeValue(ctx, constructor);
    JSValue resolving_functions[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_functions);
    JSValue result = JS_Call(ctx, resolving_functions[0], JS_UNDEFINED, 0, nullptr);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, resolving_functions[0]);
    JS_FreeValue(ctx, resolving_functions[1]);
    return promise;
  }
  JS_FreeValue(ctx, constructor);

  JSValue pending = JS_GetPropertyStr(ctx, this_val, kCustomElementPending);
  JSValue record = JS_GetPropertyStr(ctx, pending, name.c_str());
  if (!JS_IsUndefined(record)) {
    JSValue promise = JS_GetPropertyStr(ctx, record, "promise");
    JS_FreeValue(ctx, record);
    JS_FreeValue(ctx, pending);
    return promise;
  }
  JS_FreeValue(ctx, record);

  JSValue resolving_functions[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_functions);
  record = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, record, "promise", JS_DupValue(ctx, promise));
  JS_SetPropertyStr(ctx, record, "resolve", resolving_functions[0]);
  JS_SetPropertyStr(ctx, record, "reject", resolving_functions[1]);
  JS_SetPropertyStr(ctx, pending, name.c_str(), record);
  JS_FreeValue(ctx, pending);
  return promise;
}

JSValue CustomElementsUpgrade(JSContext* /*ctx*/,
                              JSValueConst /*this_val*/,
                              int /*argc*/,
                              JSValueConst* /*argv*/)
{
  return JS_UNDEFINED;
}

JSValue
CryptoGetRandomValues(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv)
{
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "getRandomValues requires an integer TypedArray");
  }

  const int array_type = JS_GetTypedArrayType(argv[0]);
  if (array_type < JS_TYPED_ARRAY_UINT8C || array_type > JS_TYPED_ARRAY_BIG_UINT64) {
    return JS_ThrowTypeError(ctx, "getRandomValues requires an integer TypedArray");
  }

  std::size_t byte_offset = 0;
  std::size_t byte_length = 0;
  std::size_t bytes_per_element = 0;
  JSValue buffer =
      JS_GetTypedArrayBuffer(ctx, argv[0], &byte_offset, &byte_length, &bytes_per_element);
  if (JS_IsException(buffer)) {
    return JS_EXCEPTION;
  }
  if (byte_length > 65536) {
    JS_FreeValue(ctx, buffer);
    return ThrowDomException(ctx, "QuotaExceededError", "byte length exceeds 65536");
  }

  std::size_t buffer_size = 0;
  unsigned char* buffer_data = JS_GetArrayBuffer(ctx, &buffer_size, buffer);
  if (buffer_data == nullptr || byte_offset > buffer_size ||
      byte_length > buffer_size - byte_offset) {
    JS_FreeValue(ctx, buffer);
    return JS_ThrowTypeError(ctx, "getRandomValues requires a valid integer TypedArray");
  }
  const bool filled =
      security::FillRandomBytes(std::span<unsigned char>(buffer_data + byte_offset, byte_length));
  JS_FreeValue(ctx, buffer);
  if (!filled) {
    return ThrowDomException(ctx, "OperationError", "secure random generation failed");
  }
  return JS_DupValue(ctx, argv[0]);
}

} // namespace

void InstallCustomElementRegistry(JSContext* ctx, JSValue global)
{
  JSValue registry = JS_NewObject(ctx);
  DefineGeneratedGlobalBindingRegistry(ctx, registry);
  JS_SetPropertyStr(ctx, registry, kCustomElementDefinitions, JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, registry, kCustomElementPending, JS_NewObject(ctx));

  JS_SetPropertyStr(ctx, global, "customElements", registry);
}

void InstallCrypto(JSContext* ctx, JSValue global)
{
  JSValue crypto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx,
                    crypto,
                    "getRandomValues",
                    JS_NewCFunction(ctx, CryptoGetRandomValues, "getRandomValues", 1));
  JS_SetPropertyStr(ctx, global, "crypto", crypto);
}

// The engine's reported platform string (navigator.platform), matching what
// mainstream browsers report per OS.
const char* NavigatorPlatform()
{
#if defined(_WIN32)
  return "Win32";
#elif defined(__APPLE__)
  return "MacIntel";
#else
  return "Linux x86_64";
#endif
}

JSValue TimerCreate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "setTimeout/setInterval require a handler");
  }
  int64_t ms = 0;
  if (argc >= 2) {
    if (JS_ToInt64(ctx, &ms, argv[1]) != 0) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return JS_EXCEPTION;
    }
  }
  if (ms < 0) {
    ms = 0;
  }
  Impl::Timer timer;
  timer.id = impl->next_timer_id++;
  if (JS_IsFunction(ctx, argv[0])) {
    timer.callback = JS_DupValue(ctx, argv[0]);
  } else {
    // TimerHandler is (DOMString or Function): anything else is stringified
    // and compiled when the timer fires, like a browser's legacy string form
    // (i.sso.sina.com.cn/js/ssologin.js does
    // setTimeout("SinaSSOController.updateCookie(...)")).
    std::size_t length = 0;
    const char* code = JS_ToCStringLen(ctx, &length, argv[0]);
    if (code == nullptr) {
      return JS_EXCEPTION;
    }
    timer.code.assign(code, length);
    JS_FreeCString(ctx, code);
  }
  timer.due = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  timer.interval = std::chrono::milliseconds(ms);
  timer.repeating = magic == 1;
  const int64_t timer_id = timer.id;
  impl->timers.push_back(timer); // Timer is trivially copyable; the copy owns the callback
  return JS_NewInt64(ctx, timer_id);
}

JSValue
TimerClear(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int /*magic*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_UNDEFINED;
  }
  int64_t id = 0;
  if (argc >= 1) {
    if (JS_ToInt64(ctx, &id, argv[0]) != 0) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return JS_UNDEFINED;
    }
  }
  // Remember the id even when it is not in |timers|: it may be inside the
  // running turn's due snapshot (RunPendingTimers), which this clear cannot
  // reach -- the turn checks this set before firing and before deferring.
  impl->cleared_timer_ids.insert(static_cast<int>(id));
  for (auto it = impl->timers.begin(); it != impl->timers.end(); ++it) {
    if (it->id == id) {
      JS_FreeValue(ctx, it->callback);
      impl->timers.erase(it);
      break;
    }
  }
  return JS_UNDEFINED;
}

// ---------------------------------------------------------------------------
// Window-level event functions.
//
// The window is a plain object (not a node), but in this minimal model the
// window and the document share one event target set: window-level listeners
// are stored under the document node.  So window.addEventListener(...) (and
// the bare global addEventListener(...) aliases) forward to the document.
// ---------------------------------------------------------------------------

JSValue WindowAddEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  JSValue doc_wrap = impl->WrapNode(&impl->document);
  JSValue result = NodeAddEventListener(ctx, doc_wrap, argc, argv);
  JS_FreeValue(ctx, doc_wrap);
  return result;
}

JSValue
WindowRemoveEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  JSValue doc_wrap = impl->WrapNode(&impl->document);
  JSValue result = NodeRemoveEventListener(ctx, doc_wrap, argc, argv);
  JS_FreeValue(ctx, doc_wrap);
  return result;
}

JSValue WindowDispatchEvent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  JSValue doc_wrap = impl->WrapNode(&impl->document);
  JSValue result = NodeDispatchEvent(ctx, doc_wrap, argc, argv);
  JS_FreeValue(ctx, doc_wrap);
  return result;
}

// ---------------------------------------------------------------------------
// Event objects.
//
// `new Event(type, {bubbles, cancelable})` creates a real Event whose
// prototype exposes type/target/currentTarget/bubbles/cancelable/
// defaultPrevented/eventPhase/timeStamp and the standard methods.  Events
// created internally by a dispatch (including plain {type: ...} shortcuts)
// carry the same state.  The mutable dispatch state lives in the opaque
// EventWrapper; target/currentTarget are regular properties on the object.
// ---------------------------------------------------------------------------

// ---- location ---------------------------------------------------------------

// Splits an absolute URL string into its Location components using simple
// string parsing so the javascript layer stays decoupled from the url module.
struct LocationParts
{
  std::string protocol; // "https:"
  std::string host;     // "www.example.com:8080"
  std::string hostname; // "www.example.com"
  std::string port;     // "8080" (empty when the URL has no port)
  std::string pathname; // "/a/b" (empty when the URL has no path)
  std::string search;   // "?x=1" (empty when absent)
  std::string hash;     // "#frag" (empty when absent)
  std::string origin;   // "https://www.example.com:8080"
};

LocationParts ParseLocationParts(std::string_view href)
{
  LocationParts out;
  std::size_t path_start = 0;
  const std::size_t scheme_end = href.find("://");
  if (scheme_end == std::string_view::npos) {
    // Bare path (no scheme, e.g. a local form submission target): the whole
    // string is the path plus an optional query/fragment.
    const std::size_t colon = href.find(':');
    if (colon != std::string_view::npos) {
      out.protocol = std::string(href.substr(0, colon + 1));
    }
  } else {
    out.protocol = std::string(href.substr(0, scheme_end + 1));
    std::size_t i = scheme_end + 3;
    const std::size_t ps = href.find_first_of("/?#", i);
    const std::size_t host_end = ps == std::string_view::npos ? href.size() : ps;
    out.host = std::string(href.substr(i, host_end - i));
    // The origin must come from the URL/origin model, not from string
    // concatenation.  `out.protocol + "//" + out.host` produced "file://"
    // and "data://"-style constant origins for opaque-origin schemes, which
    // would have made every file: (or data:) document same-origin with every
    // other one, and returned "" for a file: URL.  url::Url::Origin() applies
    // the HTML rule: non-special schemes have an opaque origin, serialized
    // as "null".
    if (const auto parsed = url::Url::Parse(href)) {
      out.origin = parsed.value().Origin();
    } else {
      out.origin = "null";
    }
    const std::size_t colon = out.host.rfind(':');
    if (colon != std::string::npos) {
      out.hostname = out.host.substr(0, colon);
      out.port = out.host.substr(colon + 1);
    } else {
      out.hostname = out.host;
    }
    path_start = ps == std::string_view::npos ? href.size() : ps;
  }

  // Path / search / hash extraction shared by both cases.
  const std::size_t q = href.find('?', path_start);
  const std::size_t h = href.find('#', path_start);
  const std::size_t path_end = std::min(q == std::string_view::npos ? href.size() : q,
                                        h == std::string_view::npos ? href.size() : h);
  if (path_start < href.size()) {
    out.pathname = std::string(href.substr(path_start, path_end - path_start));
  }
  if (q != std::string_view::npos) {
    const std::size_t search_end = h == std::string_view::npos ? href.size() : h;
    out.search = std::string(href.substr(q, search_end - q));
  }
  if (h != std::string_view::npos) {
    out.hash = std::string(href.substr(h));
  }
  return out;
}

// Resolves a (possibly relative) target against the page base, falling back to
// the raw string when resolution is unavailable or fails.
std::string ResolveLocationTarget(Impl* impl, std::string_view target)
{
  if (impl->apis.resolve_url) {
    const std::string resolved = impl->apis.resolve_url(std::string(target));
    if (!resolved.empty()) {
      return resolved;
    }
  }
  return std::string(target);
}

JSValue LocationHrefGetter(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_NewStringLen(ctx, "", 0);
  }
  const std::string& href = impl->document_url;
  return JS_NewStringLen(ctx, href.data(), href.size());
}

JSValue LocationHrefSetter(JSContext* ctx, JSValueConst this_val, JSValueConst value)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.navigate) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string target = ArgString(ctx, value, &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  impl->apis.navigate(ResolveLocationTarget(impl, target));
  return JS_UNDEFINED;
}

// Read-only Location parts, dispatched by magic (see kLocationMagic below).
JSValue LocationPropGetter(JSContext* ctx, JSValueConst this_val, int magic)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_NewStringLen(ctx, "", 0);
  }
  const LocationParts parts = ParseLocationParts(impl->document_url);
  const std::string* value = nullptr;
  switch (magic) {
  case 0:
    value = &parts.protocol;
    break;
  case 1:
    value = &parts.host;
    break;
  case 2:
    value = &parts.hostname;
    break;
  case 3:
    value = &parts.port;
    break;
  case 4:
    value = &parts.pathname;
    break;
  case 5:
    value = &parts.search;
    break;
  case 6:
    value = &parts.hash;
    break;
  case 7:
    value = &parts.origin;
    break;
  default:
    return JS_NewStringLen(ctx, "", 0);
  }
  return JS_NewStringLen(ctx, value->data(), value->size());
}

JSValue LocationAssign(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.navigate) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string target = ArgString(ctx, argc >= 1 ? argv[0] : JS_UNDEFINED, &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  impl->apis.navigate(ResolveLocationTarget(impl, target));
  return JS_UNDEFINED;
}

JSValue LocationReplace(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.navigate) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string target = ArgString(ctx, argc >= 1 ? argv[0] : JS_UNDEFINED, &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  // Replace is a documented approximation: the synchronous engine has no
  // back/forward entry for the navigating page to swap, so it behaves like
  // assign().
  impl->apis.navigate(ResolveLocationTarget(impl, target));
  return JS_UNDEFINED;
}

JSValue LocationReload(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.reload) {
    return JS_UNDEFINED;
  }
  impl->apis.reload();
  return JS_UNDEFINED;
}

JSValue
LocationToString(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  return LocationHrefGetter(ctx, this_val);
}

// Reads a scroll target (x, y) from a call's arguments: either two numbers
// (x, y) or an options object {left, top}.  Returns false on conversion error.
bool ReadScrollTarget(JSContext* ctx, int argc, JSValueConst* argv, double* x, double* y)
{
  *x = 0;
  *y = 0;
  if (argc >= 1 && JS_IsNumber(argv[0])) {
    if (JS_ToFloat64(ctx, x, argv[0]) != 0) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return false;
    }
    if (argc >= 2 && JS_ToFloat64(ctx, y, argv[1]) != 0) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return false;
    }
    return true;
  }
  if (argc >= 1) {
    // Options object: {left, top, behavior} (behavior is accepted but ignored;
    // both smooth and instant act instantly — documented).
    JSValue left = JS_GetPropertyStr(ctx, argv[0], "left");
    JSValue top = JS_GetPropertyStr(ctx, argv[0], "top");
    if (JS_IsNumber(left)) {
      (void)JS_ToFloat64(ctx, x, left);
    }
    if (JS_IsNumber(top)) {
      (void)JS_ToFloat64(ctx, y, top);
    }
    JS_FreeValue(ctx, left);
    JS_FreeValue(ctx, top);
    return true;
  }
  return true;
}

// window.scrollX/scrollY/pageXOffset/pageYOffset: live reads off the browser
// layer's scroll offset.  Magic 0/2 -> x, 1/3 -> y (pageXOffset==scrollX,
// pageYOffset==scrollY).
JSValue WindowScrollOffsetGetter(JSContext* ctx, JSValueConst this_val, int magic)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.scroll_offset) {
    return JS_NewInt32(ctx, 0);
  }
  const auto offset = impl->apis.scroll_offset();
  return JS_NewFloat64(ctx, (magic & 1) ? offset.second : offset.first);
}

JSValue WindowViewportGetter(JSContext* ctx, JSValueConst this_val, int magic)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_NewInt32(ctx, magic == 3 ? 1 : 800);
  }
  const std::pair<int, int> size =
      impl->apis.viewport_size ? impl->apis.viewport_size() : std::pair<int, int>{800, 600};
  switch (magic) {
  case 0:
    return JS_NewInt32(ctx, size.first);
  case 1:
  case 2:
    return JS_NewInt32(ctx, size.second);
  default:
    return JS_NewFloat64(ctx,
                         impl->apis.device_pixel_ratio ? impl->apis.device_pixel_ratio() : 1.0);
  }
}

// screen.width/height/availWidth/availHeight/colorDepth/pixelDepth (magic
// 0..5).  There is no display-size query yet, so the values follow the live
// layout viewport like every other engine consumer; color depth is 24.
JSValue ScreenPropGetter(JSContext* ctx, JSValueConst this_val, int magic)
{
  Impl* impl = ImplFor(ctx, this_val);
  std::pair<int, int> size{800, 600};
  if (impl != nullptr && impl->apis.viewport_size) {
    size = impl->apis.viewport_size();
  }
  switch (magic) {
  case 0:
  case 2:
    return JS_NewInt32(ctx, size.first);
  case 1:
  case 3:
    return JS_NewInt32(ctx, size.second);
  default:
    return JS_NewInt32(ctx, 24);
  }
}

JSValue WindowScrollTo(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.scroll_to) {
    return JS_UNDEFINED;
  }
  double x = 0;
  double y = 0;
  if (!ReadScrollTarget(ctx, argc, argv, &x, &y)) {
    return JS_EXCEPTION;
  }
  impl->apis.scroll_to(x, y);
  return JS_UNDEFINED;
}

JSValue WindowScrollBy(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.scroll_to || !impl->apis.scroll_offset) {
    return JS_UNDEFINED;
  }
  double dx = 0;
  double dy = 0;
  if (!ReadScrollTarget(ctx, argc, argv, &dx, &dy)) {
    return JS_EXCEPTION;
  }
  const auto current = impl->apis.scroll_offset();
  impl->apis.scroll_to(current.first + dx, current.second + dy);
  return JS_UNDEFINED;
}

namespace {

// JSON.stringify's a history state value; undefined state yields "" (null).
std::string StringifyHistoryState(JSContext* ctx, JSValueConst state)
{
  if (JS_IsUndefined(state)) {
    return std::string();
  }
  JSValue json = JS_JSONStringify(ctx, state, JS_UNDEFINED, JS_UNDEFINED);
  if (JS_IsException(json)) {
    JS_FreeValue(ctx, JS_GetException(ctx));
    return std::string();
  }
  bool ok = false;
  const std::string text = ArgString(ctx, json, &ok);
  JS_FreeValue(ctx, json);
  return ok ? text : std::string();
}

// The origin tuple (scheme://host:port) of |url|, or "" when unparseable.
// Parses |url| into an Origin, for same-origin comparisons that must treat
// opaque origins correctly.  Returns false when the URL does not parse, which
// is the "no usable origin" case callers must treat as "cannot prove
// cross-origin".
bool TryParseOrigin(const std::string& url, security::Origin& out)
{
  const base::Result<url::Url> parsed = url::Url::Parse(url);
  if (!parsed.has_value()) {
    return false;
  }
  out = security::Origin::FromUrl(parsed.value());
  return true;
}

// Shared body of HistoryPushState/HistoryReplaceState.  |replace| selects the
// replacement vs push semantics.  Returns the exception value on failure.
JSValue HistoryMutateState(
    JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, bool replace)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  const std::string state_json = StringifyHistoryState(ctx, argc >= 1 ? argv[0] : JS_UNDEFINED);
  // pushState(state, unused, url): the URL is the 3rd argument (the 2nd is the
  // obsolete title, ignored).  An empty/missing URL keeps the current one.
  std::string target;
  if (argc >= 3) {
    bool ok = false;
    target = ArgString(ctx, argv[2], &ok);
    if (!ok) {
      return JS_EXCEPTION;
    }
  }
  std::string resolved;
  if (!target.empty()) {
    resolved = ResolveLocationTarget(impl, target);
    if (resolved.empty()) {
      return ThrowDomException(ctx, "SecurityError", "cannot resolve pushState URL");
    }
    // Cross-origin guard.  This must compare Origin *values*, not their
    // serialized form: every opaque origin serializes to the string "null", so
    // a string comparison treated any two opaque-origin pages (data:, file:,
    // blob:, ...) as same-origin and let the history entry through.  Use
    // IsSameOrigin, which returns false whenever either side is opaque.
    // Only meaningful when both URLs parse; a raw relative string (the
    // fallback when no resolver is wired) has no origin, so it cannot be
    // cross-origin.
    security::Origin current_origin;
    security::Origin resolved_origin;
    if (TryParseOrigin(impl->document_url, current_origin) &&
        TryParseOrigin(resolved, resolved_origin) &&
        !current_origin.IsSameOrigin(resolved_origin)) {
      return ThrowDomException(ctx, "SecurityError", "pushState to a cross-origin URL");
    }
  }
  // The binder's URL view advances for the rest of the page's lifetime, so
  // location.href / document.URL / baseURI reflect the new entry.  When the
  // history callbacks are absent (unwired/tests) the URL still advances but no
  // entry is recorded.
  impl->document_url = resolved.empty() ? impl->document_url : resolved;
  if (replace) {
    if (impl->apis.history_replace) {
      impl->apis.history_replace(impl->document_url);
    }
  } else if (impl->apis.history_push) {
    impl->apis.history_push(impl->document_url);
  }
  if (impl->apis.history_state_set) {
    impl->apis.history_state_set(state_json);
  }
  return JS_UNDEFINED;
}

} // namespace

JSValue HistoryBack(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.history_go) {
    return JS_ThrowTypeError(ctx, "history is not wired");
  }
  impl->apis.history_go(-1);
  return JS_UNDEFINED;
}

JSValue HistoryForward(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.history_go) {
    return JS_ThrowTypeError(ctx, "history is not wired");
  }
  impl->apis.history_go(1);
  return JS_UNDEFINED;
}

JSValue HistoryGo(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || !impl->apis.history_go) {
    return JS_ThrowTypeError(ctx, "history is not wired");
  }
  int64_t delta = 0;
  if (argc >= 1) {
    if (JS_ToInt64(ctx, &delta, argv[0]) != 0) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return JS_EXCEPTION;
    }
  }
  impl->apis.history_go(static_cast<int>(delta));
  return JS_UNDEFINED;
}

JSValue HistoryPushState(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return HistoryMutateState(ctx, this_val, argc, argv, /*replace=*/false);
}

JSValue HistoryReplaceState(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return HistoryMutateState(ctx, this_val, argc, argv, /*replace=*/true);
}

JSValue HistoryGetLength(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  const int64_t length = impl->apis.history_length ? impl->apis.history_length() : 1;
  return JS_NewInt64(ctx, length);
}

JSValue HistoryGetState(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  const std::string json = impl->apis.history_state_get ? impl->apis.history_state_get() : "";
  if (json.empty()) {
    return JS_NULL;
  }
  JSValue value = JS_ParseJSON(ctx, json.c_str(), json.size(), "<state>");
  if (JS_IsException(value)) {
    JS_FreeValue(ctx, JS_GetException(ctx));
    return JS_NULL;
  }
  return value;
}

namespace {

double PerformanceTimeNowMs(Impl& impl)
{
  const auto elapsed = std::chrono::steady_clock::now() - impl.performance_origin;
  return std::chrono::duration<double, std::milli>(elapsed).count();
}

} // namespace

JSValue PerformanceNow(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  return JS_NewFloat64(ctx, PerformanceTimeNowMs(*impl));
}

namespace {

// PerformanceEntry.toJSON(): a plain copy of the four exposed fields, as the
// Performance Timeline spec defines it.
JSValue
PerformanceEntryToJSON(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  JSValue out = JS_NewObject(ctx);
  for (const char* key : {"name", "entryType", "startTime", "duration"}) {
    JSValue value = JS_GetPropertyStr(ctx, this_val, key);
    if (JS_IsException(value)) {
      JS_FreeValue(ctx, out);
      return JS_EXCEPTION;
    }
    JS_SetPropertyStr(ctx, out, key, value); // steals
  }
  return out;
}

JSValue MakePerformanceEntry(JSContext* ctx,
                             std::string_view name,
                             std::string_view entry_type,
                             double start_time,
                             double duration)
{
  JSValue entry = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, entry, "name", JS_NewStringLen(ctx, name.data(), name.size()));
  JS_SetPropertyStr(
      ctx, entry, "entryType", JS_NewStringLen(ctx, entry_type.data(), entry_type.size()));
  JS_SetPropertyStr(ctx, entry, "startTime", JS_NewFloat64(ctx, start_time));
  JS_SetPropertyStr(ctx, entry, "duration", JS_NewFloat64(ctx, duration));
  JS_SetPropertyStr(
      ctx, entry, "toJSON", JS_NewCFunction(ctx, PerformanceEntryToJSON, "toJSON", 0));
  return entry;
}

JSValue MakeNavigationPerformanceEntry(JSContext* ctx, Impl& impl)
{
  return MakePerformanceEntry(
      ctx, impl.document_url, "navigation", 0.0, PerformanceTimeNowMs(impl));
}

// Every entry the document produced, in creation order: the navigation entry
// first (it has startTime 0), then User Timing marks/measures.
JSValue MakePerformanceEntries(JSContext* ctx, Impl& impl, std::string_view type_filter)
{
  JSValue entries = JS_NewArray(ctx);
  uint32_t index = 0;
  const auto push = [&](JSValue entry) {
    JS_SetPropertyUint32(ctx, entries, index++, entry); // steals
  };
  if (type_filter.empty() || type_filter == "navigation") {
    push(MakeNavigationPerformanceEntry(ctx, impl));
  }
  for (const Impl::UserTimingEntry& entry : impl.user_timing_entries) {
    if (!type_filter.empty() && type_filter != entry.entry_type) {
      continue;
    }
    push(MakePerformanceEntry(ctx, entry.name, entry.entry_type, entry.start_time, entry.duration));
  }
  return entries;
}

// User Timing L3 §3.1: a mark name that collides with a legacy PerformanceTiming
// attribute (or with "navigation") is reserved and must throw a SyntaxError.
bool IsReservedMarkName(std::string_view name)
{
  static constexpr std::string_view kReserved[] = {"navigation",
                                                   "navigationStart",
                                                   "unloadEventStart",
                                                   "unloadEventEnd",
                                                   "redirectStart",
                                                   "redirectEnd",
                                                   "fetchStart",
                                                   "domainLookupStart",
                                                   "domainLookupEnd",
                                                   "connectStart",
                                                   "connectEnd",
                                                   "secureConnectionStart",
                                                   "requestStart",
                                                   "responseStart",
                                                   "responseEnd",
                                                   "domLoading",
                                                   "domInteractive",
                                                   "domContentLoadedEventStart",
                                                   "domContentLoadedEventEnd",
                                                   "domComplete",
                                                   "loadEventStart",
                                                   "loadEventEnd"};
  return std::find(std::begin(kReserved), std::end(kReserved), name) != std::end(kReserved);
}

// Resolves a mark reference for performance.measure().  An empty name means
// "the navigation start" for startMark and "now" for endMark (User Timing L3
// §3.2.2).  Returns false when a non-empty mark has never been recorded.
bool ResolveMarkTime(
    Impl& impl, std::string_view name, bool is_start, double* out, std::string* error)
{
  if (name.empty()) {
    *out = is_start ? 0.0 : PerformanceTimeNowMs(impl);
    return true;
  }
  for (auto it = impl.user_timing_entries.rbegin(); it != impl.user_timing_entries.rend(); ++it) {
    if (it->entry_type == "mark" && it->name == name) {
      *out = it->start_time;
      return true;
    }
  }
  *error = "The mark '" + std::string(name) + "' does not exist.";
  return false;
}

} // namespace

JSValue
PerformanceGetEntries(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  return MakePerformanceEntries(ctx, *impl, {});
}

JSValue
PerformanceGetEntriesByType(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc == 0) {
    return JS_NewArray(ctx);
  }
  std::size_t size = 0;
  const char* type = JS_ToCStringLen(ctx, &size, argv[0]);
  if (type == nullptr) {
    return JS_EXCEPTION;
  }
  const std::string type_string(type, size);
  JS_FreeCString(ctx, type);
  return MakePerformanceEntries(ctx, *impl, type_string);
}

JSValue
PerformanceGetEntriesByName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc == 0) {
    return JS_ThrowTypeError(ctx, "getEntriesByName requires a name");
  }
  std::size_t name_size = 0;
  const char* name = JS_ToCStringLen(ctx, &name_size, argv[0]);
  if (name == nullptr) {
    return JS_EXCEPTION;
  }
  const std::string name_string(name, name_size);
  JS_FreeCString(ctx, name);
  std::string type_filter;
  if (argc >= 2 && !JS_IsUndefined(argv[1])) {
    std::size_t type_size = 0;
    const char* type = JS_ToCStringLen(ctx, &type_size, argv[1]);
    if (type == nullptr) {
      return JS_EXCEPTION;
    }
    type_filter.assign(type, type_size);
    JS_FreeCString(ctx, type);
  }

  JSValue entries = JS_NewArray(ctx);
  uint32_t index = 0;
  if ((type_filter.empty() || type_filter == "navigation") && impl->document_url == name_string) {
    JS_SetPropertyUint32(ctx, entries, index++, MakeNavigationPerformanceEntry(ctx, *impl));
  }
  for (const Impl::UserTimingEntry& entry : impl->user_timing_entries) {
    if (entry.name != name_string || (!type_filter.empty() && type_filter != entry.entry_type)) {
      continue;
    }
    JS_SetPropertyUint32(
        ctx,
        entries,
        index++,
        MakePerformanceEntry(ctx, entry.name, entry.entry_type, entry.start_time, entry.duration));
  }
  return entries;
}

JSValue PerformanceMark(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc == 0) {
    return JS_ThrowTypeError(ctx, "mark requires a name");
  }
  std::size_t size = 0;
  const char* raw = JS_ToCStringLen(ctx, &size, argv[0]);
  if (raw == nullptr) {
    return JS_EXCEPTION;
  }
  const std::string name(raw, size);
  JS_FreeCString(ctx, raw);
  if (IsReservedMarkName(name)) {
    return ThrowDomException(ctx, "SyntaxError", "the mark name '" + name + "' is reserved");
  }
  double start_time = PerformanceTimeNowMs(*impl);
  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue value = JS_GetPropertyStr(ctx, argv[1], "startTime");
    if (JS_IsException(value)) {
      return JS_EXCEPTION;
    }
    if (!JS_IsUndefined(value)) {
      double parsed = 0.0;
      if (JS_ToFloat64(ctx, &parsed, value) != 0) {
        JS_FreeValue(ctx, value);
        return JS_EXCEPTION;
      }
      start_time = parsed;
    }
    JS_FreeValue(ctx, value);
  }
  impl->user_timing_entries.push_back({"", "", 0.0, 0.0});
  Impl::UserTimingEntry& entry = impl->user_timing_entries.back();
  entry.name = name;
  entry.entry_type = "mark";
  entry.start_time = start_time;
  entry.duration = 0.0;
  return JS_UNDEFINED;
}

JSValue PerformanceMeasure(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc == 0) {
    return JS_ThrowTypeError(ctx, "measure requires a name");
  }
  std::size_t size = 0;
  const char* raw = JS_ToCStringLen(ctx, &size, argv[0]);
  if (raw == nullptr) {
    return JS_EXCEPTION;
  }
  const std::string name(raw, size);
  JS_FreeCString(ctx, raw);

  std::string start_mark;
  std::string end_mark;
  if (argc >= 2 && JS_IsObject(argv[1]) && !JS_IsNull(argv[1])) {
    for (const auto& [key, target] :
         {std::pair{"start", &start_mark}, std::pair{"end", &end_mark}}) {
      JSValue value = JS_GetPropertyStr(ctx, argv[1], key);
      if (JS_IsException(value)) {
        return JS_EXCEPTION;
      }
      if (!JS_IsUndefined(value)) {
        std::size_t value_size = 0;
        const char* text = JS_ToCStringLen(ctx, &value_size, value);
        if (text == nullptr) {
          JS_FreeValue(ctx, value);
          return JS_EXCEPTION;
        }
        target->assign(text, value_size);
        JS_FreeCString(ctx, text);
      }
      JS_FreeValue(ctx, value);
    }
  } else {
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
      std::size_t value_size = 0;
      const char* text = JS_ToCStringLen(ctx, &value_size, argv[1]);
      if (text == nullptr) {
        return JS_EXCEPTION;
      }
      start_mark.assign(text, value_size);
      JS_FreeCString(ctx, text);
    }
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
      std::size_t value_size = 0;
      const char* text = JS_ToCStringLen(ctx, &value_size, argv[2]);
      if (text == nullptr) {
        return JS_EXCEPTION;
      }
      end_mark.assign(text, value_size);
      JS_FreeCString(ctx, text);
    }
  }

  double start_time = 0.0;
  double end_time = 0.0;
  std::string error;
  if (!ResolveMarkTime(*impl, start_mark, true, &start_time, &error) ||
      !ResolveMarkTime(*impl, end_mark, false, &end_time, &error)) {
    return ThrowDomException(ctx, "SyntaxError", error);
  }
  if (end_time < start_time) {
    return ThrowDomException(
        ctx, "InvalidStateError", "measure: the end time precedes the start time");
  }
  impl->user_timing_entries.push_back({name, "measure", start_time, end_time - start_time});
  return JS_UNDEFINED;
}

namespace {

// clearMarks()/clearMeasures(): drop every entry of |type|, or only the ones
// whose name matches the (optional) first argument.
JSValue ClearUserTimingEntries(
    JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, std::string_view type)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  std::string name;
  bool has_name = false;
  if (argc >= 1 && !JS_IsUndefined(argv[0])) {
    std::size_t size = 0;
    const char* raw = JS_ToCStringLen(ctx, &size, argv[0]);
    if (raw == nullptr) {
      return JS_EXCEPTION;
    }
    name.assign(raw, size);
    JS_FreeCString(ctx, raw);
    has_name = true;
  }
  auto& entries = impl->user_timing_entries;
  entries.erase(std::remove_if(entries.begin(),
                               entries.end(),
                               [&](const Impl::UserTimingEntry& entry) {
                                 return entry.entry_type == type &&
                                        (!has_name || entry.name == name);
                               }),
                entries.end());
  return JS_UNDEFINED;
}

} // namespace

JSValue PerformanceClearMarks(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return ClearUserTimingEntries(ctx, this_val, argc, argv, "mark");
}

JSValue
PerformanceClearMeasures(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return ClearUserTimingEntries(ctx, this_val, argc, argv, "measure");
}

JSValue PerformanceSetResourceTimingBufferSize(JSContext* ctx,
                                               JSValueConst this_val,
                                               int argc,
                                               JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc == 0) {
    return JS_ThrowTypeError(ctx, "setResourceTimingBufferSize requires a size");
  }
  uint32_t max_size = 0;
  if (JS_ToUint32(ctx, &max_size, argv[0]) != 0) {
    return JS_EXCEPTION;
  }
  // Resource timing entries are not produced yet, so the limit is not
  // observable; it is still stored so the API has its specified state once
  // entries start flowing.
  impl->resource_timing_buffer_size = max_size;
  return JS_UNDEFINED;
}

JSValue PerformanceClearResourceTimings(JSContext* ctx,
                                        JSValueConst this_val,
                                        int /*argc*/,
                                        JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  // The resource timing buffer is always empty (no entries are recorded yet);
  // accepting the call keeps the API surface complete for bootstrap code.
  return JS_UNDEFINED;
}

// ---------------------------------------------------------------------------
// window.matchMedia(query).
//
// Returns a MediaQueryList evaluated against the engine's fixed viewport
// (800x600@1x, see screen/innerWidth).  Supports the media-feature queries
// real sites use at bootstrap: (min|max)-(width|height): Npx, orientation,
// prefers-color-scheme, prefers-reduced-motion, and the (any-)pointer/hover
// features; a comma-separated list matches when any alternative does.  Unknown
// features resolve to false (conservative).  The list object is static (no

namespace {

bool MatchMediaQueryImpl(const std::string& query)
{
  // (min|max)-(width|height): <N>px  /  (orientation: portrait|landscape)  /
  // (prefers-color-scheme: light|dark)  /  (prefers-reduced-motion: ...)  /
  // (pointer|hover|any-pointer|any-hover: none|coarse|fine|hover).
  auto num_feature = [](const std::string& q, const char* name) -> std::optional<double> {
    const std::string prefix = name;
    const auto pos = q.find(prefix);
    if (pos == std::string::npos) {
      return std::nullopt;
    }
    const auto colon = q.find(':', pos);
    if (colon == std::string::npos) {
      return std::nullopt;
    }
    const auto paren = q.find(')', colon);
    const auto end = paren == std::string::npos ? q.size() : paren;
    std::string val = q.substr(colon + 1, end - colon - 1);
    val.erase(std::remove_if(
                  val.begin(), val.end(), [](unsigned char c) { return std::isspace(c) != 0; }),
              val.end());
    if (val.size() < 3 || val.compare(val.size() - 2, 2, "px") != 0) {
      return std::nullopt;
    }
    try {
      return std::stod(val.substr(0, val.size() - 2));
    } catch (...) {
      return std::nullopt;
    }
  };
  const bool landscape = 800.0 > 600.0;
  bool negate = false;
  std::string q = query;
  // Trim, then honor a leading "not "/"only ".
  const auto first = q.find_first_not_of(" \t");
  q = first == std::string::npos ? "" : q.substr(first);
  if (q.rfind("not ", 0) == 0) {
    negate = true;
    q = q.substr(4);
  } else if (q.rfind("only ", 0) == 0) {
    q = q.substr(5);
  }
  // A bare media type (all/screen/print) matches (print does not).
  if (q.find('(') == std::string::npos) {
    const bool type_match = q == "all" || q == "screen";
    return negate ? !type_match : type_match;
  }
  bool matched = true;
  for (std::size_t i = 0; i < q.size();) {
    const auto open = q.find('(', i);
    if (open == std::string::npos) {
      break;
    }
    const auto close = q.find(')', open);
    if (close == std::string::npos) {
      break;
    }
    const std::string expr = q.substr(open + 1, close - open - 1);
    if (auto w_min = num_feature(expr, "min-width")) {
      matched = matched && 800.0 >= *w_min;
    } else if (auto w_max = num_feature(expr, "max-width")) {
      matched = matched && 800.0 <= *w_max;
    } else if (auto h_min = num_feature(expr, "min-height")) {
      matched = matched && 600.0 >= *h_min;
    } else if (auto h_max = num_feature(expr, "max-height")) {
      matched = matched && 600.0 <= *h_max;
    } else if (expr.rfind("orientation:", 0) == 0) {
      const bool p = expr.find("portrait") != std::string::npos;
      matched = matched && (p ? !landscape : landscape);
    } else if (expr.rfind("prefers-color-scheme:", 0) == 0) {
      matched = matched && expr.find("light") != std::string::npos;
    } else if (expr.rfind("prefers-reduced-motion:", 0) == 0) {
      matched = matched && expr.find("no-preference") != std::string::npos;
    } else if (expr.rfind("any-hover:", 0) == 0) {
      matched = matched && expr.find("hover") != std::string::npos;
    } else if (expr.rfind("hover:", 0) == 0) {
      matched = matched && expr.find("hover") != std::string::npos;
    } else if (expr.rfind("any-pointer:", 0) == 0 || expr.rfind("pointer:", 0) == 0) {
      matched = matched && expr.find("fine") != std::string::npos;
    } else {
      // Unknown feature: conservative no-match for this expression.
      matched = false;
    }
    i = close + 1;
  }
  return negate ? !matched : matched;
}

} // namespace

namespace {

// Reads a MediaQueryList's hidden query/matches state.
std::string MediaQueryOf(JSContext* ctx, JSValueConst list)
{
  JSValue value = JS_GetPropertyStr(ctx, list, "__mediaQuery__");
  bool ok = false;
  const std::string out = ArgString(ctx, value, &ok);
  JS_FreeValue(ctx, value);
  return ok ? out : std::string();
}

bool MediaMatchesOf(JSContext* ctx, JSValueConst list)
{
  JSValue value = JS_GetPropertyStr(ctx, list, "__matches__");
  const bool matched = JS_ToBool(ctx, value) > 0;
  JS_FreeValue(ctx, value);
  return matched;
}

// Registers a "change" listener on a MediaQueryList (both addEventListener
// and the legacy addListener route here).
JSValue MatchMediaAddListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc < 2) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string type = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  if (type != "change" || !JS_IsFunction(ctx, argv[1])) {
    return JS_UNDEFINED;
  }
  // Dedup: the same callback registered twice is ignored (HTML spec).
  for (const Impl::MediaListener& listener : impl->media_listeners) {
    if (JS_IsStrictEqual(ctx, listener.callback, argv[1]) &&
        MediaQueryOf(ctx, this_val) == listener.query) {
      return JS_UNDEFINED;
    }
  }
  Impl::MediaListener listener;
  listener.list = JS_DupValue(ctx, this_val);
  listener.query = MediaQueryOf(ctx, this_val);
  listener.matched = MediaMatchesOf(ctx, this_val);
  listener.callback = JS_DupValue(ctx, argv[1]);
  impl->media_listeners.push_back(std::move(listener));
  return JS_UNDEFINED;
}

JSValue
MatchMediaRemoveListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc < 2) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string type = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  if (type != "change") {
    return JS_UNDEFINED;
  }
  const std::string query = MediaQueryOf(ctx, this_val);
  for (auto it = impl->media_listeners.begin(); it != impl->media_listeners.end();) {
    if (it->query == query && JS_IsStrictEqual(ctx, it->callback, argv[1])) {
      JS_FreeValue(ctx, it->list);
      JS_FreeValue(ctx, it->callback);
      it = impl->media_listeners.erase(it);
    } else {
      ++it;
    }
  }
  return JS_UNDEFINED;
}

} // namespace

// window.matchMedia(query) -> MediaQueryList.  The list carries matches/media
// plus real add/remove listeners (registered against the binder so a viewport
// media change re-evaluates them and fires "change").
JSValue WindowMatchMedia(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv)
{
  bool ok = false;
  const std::string query = argc >= 1 ? ArgString(ctx, argv[0], &ok) : std::string();
  if (!ok) {
    return JS_EXCEPTION;
  }
  // A comma-separated list matches when any alternative does.
  bool matches = false;
  std::size_t start = 0;
  while (start <= query.size()) {
    const auto comma = query.find(',', start);
    const auto part =
        query.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    if (MatchMediaQueryImpl(part)) {
      matches = true;
      break;
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }

  JSValue list = JS_NewObject(ctx);
  DefineGeneratedGlobalBindingList(ctx, list);
  JS_SetPropertyStr(ctx, list, "matches", JS_NewBool(ctx, matches));
  JS_SetPropertyStr(ctx, list, "media", JS_NewStringLen(ctx, query.data(), query.size()));
  JS_SetPropertyStr(ctx, list, "onchange", JS_NULL);
  // Hidden state used by the listener registration/removal helpers.
  JS_SetPropertyStr(ctx, list, "__mediaQuery__", JS_NewStringLen(ctx, query.data(), query.size()));
  JS_SetPropertyStr(ctx, list, "__matches__", JS_NewBool(ctx, matches));

  return list;
}

// Re-evaluates every registered MediaQueryList against the current media
// state; fires a synthetic "change" Event on each whose matches flipped.
void Impl::RefreshMediaListeners()
{
  if (ctx == nullptr) {
    return;
  }
  for (MediaListener& listener : media_listeners) {
    const bool matches = MatchMediaQueryImpl(listener.query);
    if (matches == listener.matched) {
      continue;
    }
    listener.matched = matches;
    JS_SetPropertyStr(ctx, listener.list, "matches", JS_NewBool(ctx, matches));
    JS_SetPropertyStr(ctx, listener.list, "__matches__", JS_NewBool(ctx, matches));
    JSValue event = MakeEvent("change", false, false);
    JSValue args[] = {event};
    JSValue result = JS_Call(ctx, listener.callback, listener.list, 1, args);
    if (JS_IsException(result)) {
      JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, event);
  }
}

// ---------------------------------------------------------------------------
// window.getComputedStyle(element).
//
// Returns an object with getPropertyValue(name) plus camelCase accessors for
// every property the style engine reports.  The computed values come from the
// browser layer's PageApis::computed_style callback (serialized px strings);
// without it, an empty object is returned.
// ---------------------------------------------------------------------------

JSValue
ComputedStyleGetPropertyValue(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  JSValue map = JS_GetPropertyStr(ctx, this_val, "__props__");
  if (JS_IsUndefined(map)) {
    return JS_NewString(ctx, "");
  }
  if (argc < 1) {
    JS_FreeValue(ctx, map);
    return JS_NewString(ctx, "");
  }
  bool ok = false;
  const std::string prop = ToLower(ArgString(ctx, argv[0], &ok));
  if (!ok) {
    JS_FreeValue(ctx, map);
    return JS_EXCEPTION;
  }
  JSValue v = JS_GetPropertyStr(ctx, map, prop.c_str());
  JS_FreeValue(ctx, map);
  if (JS_IsUndefined(v)) {
    return JS_NewString(ctx, "");
  }
  return v;
}

// Direct camelCase accessor: func_data[0] is the kebab-case property name.
JSValue ComputedStyleGetByName(JSContext* ctx,
                               JSValueConst this_val,
                               int /*argc*/,
                               JSValueConst* /*argv*/,
                               int /*magic*/,
                               JSValueConst* func_data)
{
  JSValue map = JS_GetPropertyStr(ctx, this_val, "__props__");
  if (JS_IsUndefined(map)) {
    return JS_NewString(ctx, "");
  }
  const char* name = JS_ToCString(ctx, func_data[0]);
  JSValue v = name != nullptr ? JS_GetPropertyStr(ctx, map, name) : JS_UNDEFINED;
  if (name != nullptr) {
    JS_FreeCString(ctx, name);
  }
  JS_FreeValue(ctx, map);
  if (JS_IsUndefined(v)) {
    return JS_NewString(ctx, "");
  }
  return v;
}

// Converts "background-color" to "backgroundColor".
std::string PropToCamel(std::string_view prop)
{
  std::string camel;
  bool upper = false;
  for (const char c : prop) {
    if (c == '-') {
      upper = true;
      continue;
    }
    camel.push_back(upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c);
    upper = false;
  }
  return camel;
}

JSValue WindowGetClosed(JSContext* /*ctx*/, JSValueConst /*this_val*/)
{
  return JS_FALSE;
}

JSValue WindowGetComputedStyle(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Element* element = argc >= 1 ? AsElement(UnwrapNode(ctx, argv[0])) : nullptr;
  if (impl == nullptr || element == nullptr) {
    return JS_ThrowTypeError(ctx, "getComputedStyle requires an element");
  }
  std::map<std::string, std::string> props;
  if (impl->apis.computed_style) {
    props = impl->apis.computed_style(element);
  }
  // The property map (kebab-case keys) is stored as a hidden property so
  // both getPropertyValue() and the camelCase accessors can read it.
  JSValue map = JS_NewObject(ctx);
  for (const auto& [name, value] : props) {
    JS_SetPropertyStr(ctx, map, name.c_str(), JS_NewString(ctx, value.c_str()));
  }
  JSValue style = JS_NewObject(ctx);
  JS_DefinePropertyValueStr(ctx, style, "__props__", JS_DupValue(ctx, map), JS_PROP_C_W_E);
  JSValue get_prop = JS_NewCFunction(ctx, ComputedStyleGetPropertyValue, "getPropertyValue", 1);
  JS_SetPropertyStr(ctx, style, "getPropertyValue", get_prop); // steals
  for (const auto& [name, value] : props) {
    (void)value;
    const std::string camel = PropToCamel(name);
    // The getter closure captures the kebab-case property name.
    JSValue name_data = JS_NewString(ctx, name.c_str());
    JSValue getter = JS_NewCFunctionData(ctx, ComputedStyleGetByName, 0, 0, 1, &name_data);
    // DefineGetter (JS_DefinePropertyGetSet) steals the getter reference.
    DefineGetter(ctx, style, camel.c_str(), getter);
    JS_FreeValue(ctx, name_data);
  }
  JS_FreeValue(ctx, map);
  return style;
}

#include "generated/global_binding_generated.inc"

} // namespace neko::javascript
