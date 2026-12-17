// neko::javascript DOM bindings — XMLHttpRequest family.
//
// Implements the practical XHR subset real pages rely on (AMD loaders such
// as esl.js, legacy jQuery code): constructor, open/setRequestHeader/send/
// abort, readyState/status/statusText/responseText/response/responseURL,
// getResponseHeader/getAllResponseHeaders, onreadystatechange/onload/onerror/
// onabort plus addEventListener for the same event types.
//
// Documented approximations:
//   * The transport is synchronous: send() performs the fetch inline (a
//     blocking call into the browser layer), but DELIVERY is asynchronous --
//     async-mode completions (the default) queue their DONE transition and
//     the readystatechange/load|error events for the next pump
//     (Impl::RunPendingTimers -> PumpXhrCompletions), so handlers registered
//     before or after send() both observe the full lifecycle, like in a
//     browser.  open(..., false) keeps the fully-synchronous behaviour
//     (complete inside send()).
//   * Non-GET methods depend on the browser layer's transport wiring; the
//     callback rejects what it cannot perform.
//   * withCredentials requires an explicit CORS grant. The transport's
//     cookie policy is separate. timeout does not yet interrupt a request.

#include "neko/security/origin.h"
#include "neko/url/url.h"

#include "binding_internal.h"
#include "headers_internal.h"

#include <algorithm>
#include <cstring>
#include <quickjs.h>
#include <string>
#include <vector>

namespace neko::javascript {
void DefineGeneratedXhrBindingProto(JSContext* ctx, JSValue proto);

namespace {

JSClassID g_xhr_class_id = 0;
std::mutex g_xhr_class_mutex;
std::unordered_set<JSRuntime*> g_xhr_class_registered;

void XhrFinalizer(JSRuntime* rt, JSValue obj)
{
  auto* w = static_cast<XhrWrapper*>(JS_GetOpaque(obj, g_xhr_class_id));
  if (w == nullptr) {
    return;
  }
  // Handlers/listeners are owned JSValues: free them with the runtime-scoped
  // API (the context may already be gone).
  JS_FreeValueRT(rt, w->on_ready_state_change);
  JS_FreeValueRT(rt, w->on_load);
  JS_FreeValueRT(rt, w->on_error);
  JS_FreeValueRT(rt, w->on_abort);
  for (auto& entry : w->listeners) {
    JS_FreeValueRT(rt, entry.second);
  }
  delete w;
}

// The wrapper owns handler JSValues in its opaque payload; without gc_mark a
// live XMLHttpRequest could collect its handlers at runtime teardown (same
// requirement as EventWrapper).
void XhrGcMark(JSRuntime* rt, JSValueConst val, JS_MarkFunc* mark_func)
{
  auto* w = static_cast<XhrWrapper*>(JS_GetOpaque(val, g_xhr_class_id));
  if (w == nullptr) {
    return;
  }
  JS_MarkValue(rt, w->on_ready_state_change, mark_func);
  JS_MarkValue(rt, w->on_load, mark_func);
  JS_MarkValue(rt, w->on_error, mark_func);
  JS_MarkValue(rt, w->on_abort, mark_func);
  for (auto& entry : w->listeners) {
    JS_MarkValue(rt, entry.second, mark_func);
  }
}

XhrWrapper* XhrOf(JSContext* /*ctx*/, JSValueConst this_val)
{
  auto* w = static_cast<XhrWrapper*>(JS_GetOpaque(this_val, g_xhr_class_id));
  if (w != nullptr && w->impl != nullptr) {
    return w;
  }
  return nullptr;
}

// Drops a queued async completion for |w| (open()/abort() while in flight):
// the XHR object is being reset, so the stored DONE transition must not fire
// later against the new state.
void CancelPendingXhrDelivery(Impl& impl, XhrWrapper* w)
{
  ++w->generation;
  if (!w->pending_delivery) {
    return;
  }
  w->pending_delivery = false;
  auto& queue = impl.pending_xhr_completions;
  for (auto it = queue.begin(); it != queue.end(); ++it) {
    if (it->wrapper == w) {
      JS_FreeValue(impl.ctx, it->self);
      queue.erase(it);
      break;
    }
  }
}

// Fires |type| ("readystatechange"|"load"|"error"|"abort") on the XHR:
// invokes the matching on* handler and every registered listener with the
// XHR object as |this|.  A throwing handler is reported like other page
// callbacks (console sink) and does not stop the remaining ones.
void FireXhrEvent(JSContext* ctx, XhrWrapper* w, JSValueConst obj, const char* type)
{
  std::vector<JSValue> handlers;
  if (type == std::string("readystatechange") && !JS_IsUndefined(w->on_ready_state_change) &&
      !JS_IsNull(w->on_ready_state_change)) {
    handlers.push_back(JS_DupValue(ctx, w->on_ready_state_change));
  }
  if (std::string(type) == "load" && !JS_IsUndefined(w->on_load) && !JS_IsNull(w->on_load)) {
    handlers.push_back(JS_DupValue(ctx, w->on_load));
  }
  if (std::string(type) == "error" && !JS_IsUndefined(w->on_error) && !JS_IsNull(w->on_error)) {
    handlers.push_back(JS_DupValue(ctx, w->on_error));
  }
  if (std::string(type) == "abort" && !JS_IsUndefined(w->on_abort) && !JS_IsNull(w->on_abort)) {
    handlers.push_back(JS_DupValue(ctx, w->on_abort));
  }
  for (auto& entry : w->listeners) {
    if (entry.first == type && IsEventListener(ctx, entry.second)) {
      handlers.push_back(JS_DupValue(ctx, entry.second));
    }
  }
  for (JSValue handler : handlers) {
    JSValue result = CallEventListener(ctx, handler, obj, 0, nullptr);
    if (JS_IsException(result)) {
      JS_FreeValue(ctx, JS_GetException(ctx)); // reported via console sink by callers otherwise
    }
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, handler);
  }
}

JSValue
XhrConstructor(JSContext* ctx, JSValueConst /*new_target*/, int /*argc*/, JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, JS_UNDEFINED);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  auto* w = new XhrWrapper();
  w->impl = impl;
  JSValue obj = JS_NewObjectProtoClass(ctx, impl->xhr_proto, g_xhr_class_id);
  if (JS_IsException(obj)) {
    delete w;
    return obj;
  }
  JS_SetOpaque(obj, w);
  return obj;
}

JSValue XhrOpen(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "open requires (method, url)");
  }
  bool ok = false;
  const std::string method = ToUpper(ArgString(ctx, argv[0], &ok));
  if (!ok) {
    return JS_EXCEPTION;
  }
  const std::string raw_url = ArgString(ctx, argv[1], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  const auto url = w->impl->ResolveResourceUrl(raw_url);
  if (url.empty())
    return JS_ThrowSyntaxError(ctx, "invalid request URL");
  w->async_requested = argc < 3 || JS_ToBool(ctx, argv[2]) > 0;
  w->method = method;
  w->url = url;
  w->request_headers.clear();
  w->status = 0;
  w->status_text.clear();
  w->response_text.clear();
  w->response_headers.clear();
  w->response_url.clear();
  // open() aborts an in-flight request (DOM Standard §5.2 open() step 7).
  CancelPendingXhrDelivery(*w->impl, w);
  w->ready_state = 1; // OPENED
  FireXhrEvent(ctx, w, this_val, "readystatechange");
  return JS_UNDEFINED;
}

JSValue XhrSetRequestHeader(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  if (argc < 2 || w->ready_state != 1) {
    return w->ready_state != 1 ? JS_ThrowTypeError(ctx, "setRequestHeader before open()")
                               : JS_ThrowTypeError(ctx, "setRequestHeader requires (name, value)");
  }
  bool ok = false;
  const std::string name = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  const std::string value = ArgString(ctx, argv[1], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  w->request_headers.emplace_back(name, value);
  return JS_UNDEFINED;
}

// open() has already cleared the old response. Keep the network-error state
// empty and publish a successful payload as a unit before notifying handlers.
void CompleteXhr(JSContext* ctx, XhrWrapper& xhr, JSValueConst self, FetchResponse* response)
{
  const auto generation = xhr.generation;
  xhr.ready_state = 4;
  if (response) {
    xhr.status = response->status;
    xhr.status_text = std::move(response->status_text);
    xhr.response_text = std::move(response->body);
    xhr.response_url = response->final_url.empty() ? xhr.url : std::move(response->final_url);
    xhr.response_headers = std::move(response->headers);
    // XHR getAllResponseHeaders uses legacy uppercased-byte ordering,
    // unlike iteration over Fetch Headers. The names remain lowercase.
    std::sort(xhr.response_headers.begin(),
              xhr.response_headers.end(),
              [](const auto& a, const auto& b) { return ToUpper(a.first) < ToUpper(b.first); });
  }
  FireXhrEvent(ctx, &xhr, self, "readystatechange");
  if (generation == xhr.generation)
    FireXhrEvent(ctx, &xhr, self, response ? "load" : "error");
}

JSValue XhrSend(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  if (w->ready_state != 1) {
    return JS_ThrowTypeError(ctx, "send before open()");
  }
  if (w->pending_delivery) {
    // DOM Standard §5.1: send() while a request is in flight is an
    // InvalidStateError (approximated with TypeError like the other state
    // checks here).
    return JS_ThrowTypeError(ctx, "send() while a request is already in flight");
  }
  if (!w->impl->apis.xhr_request) {
    return JS_ThrowTypeError(ctx, "XMLHttpRequest is not available");
  }
  std::string body;
  if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    bool ok = false;
    body = ArgString(ctx, argv[0], &ok);
    if (!ok) {
      return JS_EXCEPTION;
    }
  }
  // Origin (Fetch §2.2.3): POSTs and cross-origin requests carry it -- it is
  // what servers gate CORS grants on.  Injected here where the transport
  // seam accepts headers; window.fetch's seam has no header channel yet
  // (matrix).  A header the caller set explicitly wins.
  if (!w->impl->document_url.empty()) {
    bool send_origin = w->method == "POST";
    const base::Result<url::Url> page = url::Url::Parse(w->impl->document_url);
    const base::Result<url::Url> target = url::Url::Parse(w->url);
    if (page.has_value() && target.has_value()) {
      const security::Origin page_origin = security::Origin::FromUrl(page.value());
      const security::Origin target_origin = security::Origin::FromUrl(target.value());
      send_origin = send_origin || !page_origin.IsSameOrigin(target_origin);
    }
    const bool caller_set = std::any_of(w->request_headers.begin(),
                                        w->request_headers.end(),
                                        [](const auto& h) { return h.first == "origin"; });
    if (send_origin && !caller_set && page.has_value()) {
      w->request_headers.emplace_back("origin",
                                      security::Origin::FromUrl(page.value()).Serialize());
    }
  }
  base::Result<FetchResponse> response =
      w->impl->apis.xhr_request(w->url, w->method, w->request_headers, body);
  // CORS (Fetch §4.1): a cross-origin response must grant access before XHR
  // may read it; a failed check is a network error.
  if (response.has_value()) {
    const base::Result<void> cors =
        FilterFetchResponse(w->impl->document_url, w->url, response.value(), w->with_credentials);
    if (!cors.has_value()) {
      response = base::Err(cors.error());
    }
  }
  if (w->async_requested) {
    // Async mode (the default): send() starts the request and returns;
    // the DONE transition and the readystatechange/load|error events are
    // queued and delivered by the next pump (Impl::RunPendingTimers ->
    // PumpXhrCompletions), so handlers assigned AFTER send() observe them
    // like in a browser (jd.com's module loader depends on that order).
    // The transport itself stays synchronous -- the response is fetched
    // here, blocking -- which is a documented approximation.
    w->pending_delivery = true;
    Impl::PendingXhrCompletion task{w, JS_DupValue(ctx, this_val), w->generation, std::nullopt};
    if (response)
      task.response.emplace(std::move(response.value()));
    w->impl->pending_xhr_completions.push_back(std::move(task));
    return JS_UNDEFINED;
  }
  CompleteXhr(ctx, *w, this_val, response ? &response.value() : nullptr);
  return JS_UNDEFINED;
}

JSValue XhrAbort(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  // An in-flight async completion is dropped; the object resets and reports
  // abort when it had been opened.
  CancelPendingXhrDelivery(*w->impl, w);
  if (w->ready_state != 0) {
    w->ready_state = 0;
    w->status = 0;
    w->status_text.clear();
    w->response_text.clear();
    w->response_headers.clear();
    w->response_url.clear();
    FireXhrEvent(ctx, w, this_val, "readystatechange");
    FireXhrEvent(ctx, w, this_val, "abort");
  }
  return JS_UNDEFINED;
}

JSValue XhrGetResponseHeader(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  if (argc < 1) {
    return JS_NULL;
  }
  const auto argument = ToByteString(ctx, argv[0]);
  if (!argument)
    return JS_EXCEPTION;
  const auto name = ToLower(*argument);
  for (const auto& header : w->response_headers) {
    if (header.first == name) {
      return ByteStringValue(ctx, header.second);
    }
  }
  return JS_NULL;
}

JSValue XhrGetAllResponseHeaders(JSContext* ctx,
                                 JSValueConst this_val,
                                 int /*argc*/,
                                 JSValueConst* /*argv*/)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  std::string out;
  for (const auto& header : w->response_headers) {
    out += header.first + ": " + header.second + "\r\n";
  }
  return ByteStringValue(ctx, out);
}

JSValue XhrGetReadyState(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  return JS_NewInt32(ctx, w != nullptr ? w->ready_state : 0);
}

JSValue XhrGetStatus(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  return JS_NewInt32(ctx, w != nullptr ? w->status : 0);
}

JSValue XhrGetStatusText(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  return w ? ByteStringValue(ctx, w->status_text) : JS_NewString(ctx, "");
}

JSValue XhrGetResponseText(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  return JS_NewStringLen(
      ctx, w != nullptr ? w->response_text.data() : "", w != nullptr ? w->response_text.size() : 0);
}

JSValue XhrGetResponseUrl(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  return JS_NewString(ctx, w != nullptr ? w->response_url.c_str() : "");
}

JSValue XhrGetResponseType(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  return JS_NewString(ctx, w != nullptr ? w->response_type.c_str() : "");
}

JSValue XhrSetResponseType(JSContext* ctx, JSValueConst this_val, JSValueConst value)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  const char* text = JS_ToCString(ctx, value);
  if (text == nullptr) {
    return JS_EXCEPTION;
  }
  w->response_type = text;
  JS_FreeCString(ctx, text);
  return JS_UNDEFINED;
}

JSValue XhrGetWithCredentials(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, w->with_credentials);
}

JSValue XhrSetWithCredentials(JSContext* ctx, JSValueConst this_val, JSValueConst value)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_UNDEFINED; // WebIDL: silent no-op on an invalid receiver
  }
  w->with_credentials = JS_ToBool(ctx, value) > 0;
  return JS_UNDEFINED;
}

JSValue XhrGetTimeout(JSContext* ctx, JSValueConst this_val)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_NewFloat64(ctx, 0);
  }
  return JS_NewFloat64(ctx, w->timeout_ms);
}

JSValue XhrSetTimeout(JSContext* ctx, JSValueConst this_val, JSValueConst value)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_UNDEFINED;
  }
  double ms = 0;
  if (JS_ToFloat64(ctx, &ms, value) < 0 || ms < 0) {
    ms = 0;
  }
  w->timeout_ms = ms;
  return JS_UNDEFINED;
}

// Shared accessor factory for the four on* properties.
JSValue XhrGetHandler(JSContext* ctx, JSValueConst this_val, int magic)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_UNDEFINED;
  }
  JSValue slot = magic == 0   ? w->on_ready_state_change
                 : magic == 1 ? w->on_load
                 : magic == 2 ? w->on_error
                              : w->on_abort;
  return JS_DupValue(ctx, slot);
}

JSValue XhrSetHandler(JSContext* ctx, JSValueConst this_val, JSValueConst value, int magic)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  JSValue* slot = magic == 0   ? &w->on_ready_state_change
                  : magic == 1 ? &w->on_load
                  : magic == 2 ? &w->on_error
                               : &w->on_abort;
  JS_FreeValue(ctx, *slot);
  *slot = JS_DupValue(ctx, value);
  return JS_UNDEFINED;
}

JSValue XhrAddEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  if (argc < 2 || IsNullishListener(argv[1])) {
    return JS_UNDEFINED;
  }
  if (!IsEventListener(ctx, argv[1])) {
    return JS_ThrowTypeError(ctx, "addEventListener: the listener is not callable");
  }
  bool ok = false;
  const std::string type = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  w->listeners.emplace_back(type, JS_DupValue(ctx, argv[1]));
  return JS_UNDEFINED;
}

JSValue XhrRemoveEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* w = XhrOf(ctx, this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not an XMLHttpRequest");
  }
  if (argc < 2) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string type = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  for (auto it = w->listeners.begin(); it != w->listeners.end(); ++it) {
    if (it->first == type && JS_IsStrictEqual(ctx, it->second, argv[1])) {
      JS_FreeValue(ctx, it->second);
      w->listeners.erase(it);
      break;
    }
  }
  return JS_UNDEFINED;
}

} // namespace

void EnsureXhrClassRegistered(JSRuntime* rt)
{
  std::lock_guard<std::mutex> lock(g_xhr_class_mutex);
  EnsureNativeClassId(rt, g_xhr_class_id);
  // JS_IsRegisteredClass, not the runtime set: a freed JSRuntime's address
  // can be reused, and the bookkeeping set alone would then skip
  // registration in the new runtime (its objects would carry an unregistered
  // class and corrupt the GC list at teardown).
  if (!JS_IsRegisteredClass(rt, g_xhr_class_id)) {
    JSClassDef def;
    std::memset(&def, 0, sizeof(def));
    def.class_name = "XMLHttpRequest";
    def.finalizer = &XhrFinalizer;
    def.gc_mark = &XhrGcMark;
    JS_NewClass(rt, g_xhr_class_id, &def);
    g_xhr_class_registered.insert(rt);
  }
}

XhrWrapper* UnwrapXhr(JSValueConst value)
{
  return static_cast<XhrWrapper*>(JS_GetOpaque(value, g_xhr_class_id));
}

void InstallXhrGlobal(JSContext* ctx, Impl& impl)
{
  JSValue global = JS_GetGlobalObject(ctx);
  // C constructors do not wire new.target's .prototype automatically, so the
  // instance prototype is created here, decorated, kept in Impl (freed with
  // the other prototypes) and used by XhrConstructor via
  // JS_NewObjectProtoClass; the constructor's .prototype points at it so
  // `xhr instanceof XMLHttpRequest` works.
  impl.xhr_proto = JS_NewObject(ctx);
  JSValue proto = JS_DupValue(ctx, impl.xhr_proto);
  DefineGeneratedXhrBindingProto(ctx, proto);
  JSValue ctor =
      JS_NewCFunction2(ctx, XhrConstructor, "XMLHttpRequest", 0, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, ctor, "prototype", JS_DupValue(ctx, proto));   // steals dup
  JS_SetPropertyStr(ctx, proto, "constructor", JS_DupValue(ctx, ctor)); // steals dup
  JS_SetPropertyStr(ctx, global, "XMLHttpRequest", ctor);               // steals

  struct HandlerSlot
  {
    const char* name;
    int magic;
  };
  static constexpr std::array<HandlerSlot, 4> kHandlers = {{
      {"onreadystatechange", 0},
      {"onload", 1},
      {"onerror", 2},
      {"onabort", 3},
  }};
  for (const HandlerSlot& slot : kHandlers) {
    DefineAccessor(ctx,
                   proto,
                   slot.name,
                   MakeGetterMagic(ctx, slot.name, XhrGetHandler, slot.magic),
                   MakeSetterMagic(ctx, slot.name, XhrSetHandler, slot.magic));
  }

  JS_FreeValue(ctx, proto);
  JS_FreeValue(ctx, global);
}

// Delivers queued async XMLHttpRequest completions on the runtime's thread
// (Impl::RunPendingTimers).  Each delivery publishes the fetched response,
// performs the DONE transition and fires readystatechange + load|error,
// mirroring the browser task the send() enqueued.
int PumpXhrCompletions(Impl& impl)
{
  if (impl.pending_xhr_completions.empty()) {
    return 0;
  }
  std::vector<Impl::PendingXhrCompletion> pending;
  pending.swap(impl.pending_xhr_completions);
  int delivered = 0;
  const auto start = std::chrono::steady_clock::now();
  for (Impl::PendingXhrCompletion& entry : pending) {
    XhrWrapper* w = entry.wrapper;
    if (w && w->pending_delivery && entry.generation == w->generation) {
      w->pending_delivery = false;
      CompleteXhr(impl.ctx, *w, entry.self, entry.response ? &*entry.response : nullptr);
      // As with timers and message ports, promise jobs run between tasks,
      // including turns that have no due timers or animation frames.
      if (impl.turn_budget_ms > 0)
        impl.engine.RunPendingJobsUntil(start + std::chrono::milliseconds(impl.turn_budget_ms));
      else
        impl.engine.RunPendingJobs();
      ++delivered;
    }
    JS_FreeValue(impl.ctx, entry.self);
  }
  return delivered;
}

#include "generated/xhr_binding_generated.inc"

} // namespace neko::javascript
