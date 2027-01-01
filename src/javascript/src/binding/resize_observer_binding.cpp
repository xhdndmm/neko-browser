// neko::javascript DOM bindings — ResizeObserver.
//
// Real subset of the ResizeObserver spec: observe() reports the target's
// current border-box size (from PageApis::element_geometry) asynchronously;
// later size changes are picked up by RefreshResizeObservers (called from
// the timer pump and on scroll/resize by the browser layer), matching how
// IntersectionObserver refreshes.  Content-rect / border-box-size entries
// carry DOMRectReadOnly-shaped objects (x/y/width/height/top/right/bottom/
// left); devicePixelContentBoxSize is approximated with the same values.
//
// Bilibili's player constructs a ResizeObserver unconditionally and reads
// entry.contentRect; a missing global threw and aborted player setup.

#include "binding_internal.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <quickjs.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace neko::javascript {

JSClassID g_resize_observer_class_id = 0;
std::mutex g_resize_observer_class_mutex;
std::unordered_set<JSRuntime*> g_resize_observer_class_registered;

namespace {

struct RoTarget
{
  JSValue element = JS_UNDEFINED;
  bool reported = false;
  double last_w = -1;
  double last_h = -1;
};

struct RoWrapper
{
  Impl* impl = nullptr;
  JSValue callback = JS_UNDEFINED;
  JSValue self = JS_UNDEFINED;
  std::vector<RoTarget> targets;
  std::vector<JSValue> pending_entries;
  bool delivery_pending = false;
};

std::mutex g_ro_observers_mutex;
std::unordered_map<JSRuntime*, std::vector<RoWrapper*>> g_ro_observers;

void RoFinalizer(JSRuntime* rt, JSValue obj)
{
  auto* w = static_cast<RoWrapper*>(JS_GetOpaque(obj, g_resize_observer_class_id));
  if (w == nullptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_ro_observers_mutex);
    const auto it = g_ro_observers.find(rt);
    if (it != g_ro_observers.end()) {
      std::vector<RoWrapper*>& live = it->second;
      live.erase(std::remove(live.begin(), live.end(), w), live.end());
    }
  }
  JS_FreeValueRT(rt, w->callback);
  JS_FreeValueRT(rt, w->self);
  for (RoTarget& t : w->targets) {
    JS_FreeValueRT(rt, t.element);
  }
  for (JSValue entry : w->pending_entries) {
    JS_FreeValueRT(rt, entry);
  }
  delete w;
}

void RoGcMark(JSRuntime* rt, JSValueConst val, JS_MarkFunc* mark_func)
{
  auto* w = static_cast<RoWrapper*>(JS_GetOpaque(val, g_resize_observer_class_id));
  if (w == nullptr) {
    return;
  }
  JS_MarkValue(rt, w->callback, mark_func);
  JS_MarkValue(rt, w->self, mark_func);
  for (const RoTarget& t : w->targets) {
    JS_MarkValue(rt, t.element, mark_func);
  }
  for (JSValue entry : w->pending_entries) {
    JS_MarkValue(rt, entry, mark_func);
  }
}

void EnsureResizeObserverClassRegistered(JSRuntime* rt)
{
  std::lock_guard<std::mutex> lock(g_resize_observer_class_mutex);
  if (g_resize_observer_class_id == 0) {
    JS_NewClassID(rt, &g_resize_observer_class_id);
  }
  if (JS_IsRegisteredClass(rt, g_resize_observer_class_id)) {
    return;
  }
  JSClassDef def;
  std::memset(&def, 0, sizeof(def));
  def.class_name = "ResizeObserver";
  def.finalizer = &RoFinalizer;
  def.gc_mark = &RoGcMark;
  JS_NewClass(rt, g_resize_observer_class_id, &def);
  g_resize_observer_class_registered.insert(rt);
}

RoWrapper* UnwrapRo(JSValueConst value)
{
  return static_cast<RoWrapper*>(JS_GetOpaque(value, g_resize_observer_class_id));
}

std::pair<double, double> SizeOf(const Impl* impl, const dom::Element& el)
{
  if (!impl->apis.element_geometry) {
    return {0, 0};
  }
  const std::optional<ElementGeometry> g = impl->apis.element_geometry(el);
  if (!g.has_value()) {
    return {0, 0};
  }
  return {g->width, g->height};
}

JSValue MakeRect(JSContext* ctx, double x, double y, double w, double h)
{
  JSValue rect = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, rect, "x", JS_NewFloat64(ctx, x));
  JS_SetPropertyStr(ctx, rect, "y", JS_NewFloat64(ctx, y));
  JS_SetPropertyStr(ctx, rect, "width", JS_NewFloat64(ctx, w));
  JS_SetPropertyStr(ctx, rect, "height", JS_NewFloat64(ctx, h));
  JS_SetPropertyStr(ctx, rect, "top", JS_NewFloat64(ctx, y));
  JS_SetPropertyStr(ctx, rect, "right", JS_NewFloat64(ctx, x + w));
  JS_SetPropertyStr(ctx, rect, "bottom", JS_NewFloat64(ctx, y + h));
  JS_SetPropertyStr(ctx, rect, "left", JS_NewFloat64(ctx, x));
  return rect;
}

JSValue RoJobEntry(JSContext* ctx, int /*argc*/, JSValueConst* argv);

void ComputeRoEnqueue(JSContext* ctx, RoWrapper* w)
{
  if (w->targets.empty()) {
    return;
  }
  std::vector<JSValue> new_entries;
  for (RoTarget& t : w->targets) {
    dom::Element* el = AsElement(UnwrapNode(ctx, t.element));
    if (el == nullptr) {
      continue;
    }
    const auto [width, height] = SizeOf(w->impl, *el);
    const bool changed = !t.reported || width != t.last_w || height != t.last_h;
    if (!changed) {
      continue;
    }
    t.reported = true;
    t.last_w = width;
    t.last_h = height;
    const double dpr = w->impl->apis.device_pixel_ratio ? w->impl->apis.device_pixel_ratio() : 1.0;
    JSValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "target", JS_DupValue(ctx, t.element));
    JS_SetPropertyStr(ctx, entry, "contentRect", MakeRect(ctx, 0, 0, width, height));
    JSValue border = JS_NewArray(ctx);
    JSValue border_entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, border_entry, "inlineSize", JS_NewFloat64(ctx, width));
    JS_SetPropertyStr(ctx, border_entry, "blockSize", JS_NewFloat64(ctx, height));
    JS_SetPropertyUint32(ctx, border, 0, border_entry);
    JS_SetPropertyStr(ctx, entry, "borderBoxSize", border);
    JSValue content = JS_NewArray(ctx);
    JSValue content_entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, content_entry, "inlineSize", JS_NewFloat64(ctx, width));
    JS_SetPropertyStr(ctx, content_entry, "blockSize", JS_NewFloat64(ctx, height));
    JS_SetPropertyUint32(ctx, content, 0, content_entry);
    JS_SetPropertyStr(ctx, entry, "contentBoxSize", content);
    JSValue device = JS_NewArray(ctx);
    JSValue device_entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, device_entry, "inlineSize", JS_NewFloat64(ctx, width * dpr));
    JS_SetPropertyStr(ctx, device_entry, "blockSize", JS_NewFloat64(ctx, height * dpr));
    JS_SetPropertyUint32(ctx, device, 0, device_entry);
    JS_SetPropertyStr(ctx, entry, "devicePixelContentBoxSize", device);
    new_entries.push_back(entry);
  }
  for (JSValue e : new_entries) {
    w->pending_entries.push_back(e);
  }
  if (!new_entries.empty() && !w->delivery_pending) {
    w->delivery_pending = true;
    JSValue self = JS_DupValue(ctx, w->self);
    JS_EnqueueJob(ctx, RoJobEntry, 1, &self);
    JS_FreeValue(ctx, self);
  }
}

JSValue RoJobEntry(JSContext* ctx, int /*argc*/, JSValueConst* argv)
{
  if (argv == nullptr) {
    return JS_UNDEFINED;
  }
  RoWrapper* w = UnwrapRo(argv[0]);
  if (w == nullptr) {
    return JS_UNDEFINED;
  }
  w->delivery_pending = false;
  if (w->pending_entries.empty()) {
    return JS_UNDEFINED;
  }
  JSValue entries = JS_NewArray(ctx);
  for (std::size_t i = 0; i < w->pending_entries.size(); ++i) {
    JS_SetPropertyUint32(ctx, entries, static_cast<uint32_t>(i), w->pending_entries[i]);
  }
  w->pending_entries.clear();
  JSValue args[2] = {entries, JS_DupValue(ctx, w->self)};
  JSValue this_obj = JS_DupValue(ctx, w->self);
  JSValue result = JS_Call(ctx, w->callback, this_obj, 2, args);
  JS_FreeValue(ctx, this_obj);
  JS_FreeValue(ctx, args[1]);
  if (JS_IsException(result)) {
    JS_FreeValue(ctx, entries);
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, result);
  JS_FreeValue(ctx, entries);
  return JS_UNDEFINED;
}

JSValue RoObserve(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  RoWrapper* w = UnwrapRo(this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not a ResizeObserver");
  }
  if (argc < 1 || AsElement(UnwrapNode(ctx, argv[0])) == nullptr) {
    return JS_ThrowTypeError(ctx, "observe requires an Element");
  }
  for (const RoTarget& t : w->targets) {
    if (JS_IsStrictEqual(ctx, t.element, argv[0])) {
      return JS_UNDEFINED;
    }
  }
  RoTarget t;
  t.element = JS_DupValue(ctx, argv[0]);
  w->targets.push_back(std::move(t));
  ComputeRoEnqueue(ctx, w);
  return JS_UNDEFINED;
}

JSValue RoUnobserve(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  RoWrapper* w = UnwrapRo(this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not a ResizeObserver");
  }
  if (argc < 1) {
    return JS_UNDEFINED;
  }
  for (auto it = w->targets.begin(); it != w->targets.end(); ++it) {
    if (JS_IsStrictEqual(ctx, it->element, argv[0])) {
      JS_FreeValue(ctx, it->element);
      w->targets.erase(it);
      break;
    }
  }
  return JS_UNDEFINED;
}

JSValue RoDisconnect(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  RoWrapper* w = UnwrapRo(this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not a ResizeObserver");
  }
  for (RoTarget& t : w->targets) {
    JS_FreeValue(ctx, t.element);
  }
  w->targets.clear();
  for (JSValue e : w->pending_entries) {
    JS_FreeValue(ctx, e);
  }
  w->pending_entries.clear();
  return JS_UNDEFINED;
}

JSValue RoTakeRecords(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  RoWrapper* w = UnwrapRo(this_val);
  if (w == nullptr) {
    return JS_ThrowTypeError(ctx, "not a ResizeObserver");
  }
  JSValue records = JS_NewArray(ctx);
  for (std::size_t i = 0; i < w->pending_entries.size(); ++i) {
    JS_SetPropertyUint32(ctx, records, static_cast<uint32_t>(i), w->pending_entries[i]);
  }
  w->pending_entries.clear();
  return records;
}

JSValue
ResizeObserverConstructor(JSContext* ctx, JSValueConst /*new_target*/, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, JS_UNDEFINED);
  if (impl == nullptr) {
    return JS_ThrowTypeError(ctx, "no page runtime");
  }
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }
  auto* w = new RoWrapper();
  w->impl = impl;
  w->callback = JS_DupValue(ctx, argv[0]);
  JSValue obj =
      JS_NewObjectProtoClass(ctx, impl->resize_observer_proto, g_resize_observer_class_id);
  if (JS_IsException(obj)) {
    delete w;
    return obj;
  }
  JS_SetOpaque(obj, w);
  w->self = JS_DupValue(ctx, obj);
  {
    std::lock_guard<std::mutex> lock(g_ro_observers_mutex);
    g_ro_observers[JS_GetRuntime(ctx)].push_back(w);
  }
  return obj;
}

} // namespace

bool RefreshResizeObservers(JSContext* ctx)
{
  std::vector<RoWrapper*> observers;
  {
    std::lock_guard<std::mutex> lock(g_ro_observers_mutex);
    const auto it = g_ro_observers.find(JS_GetRuntime(ctx));
    if (it == g_ro_observers.end()) {
      return false;
    }
    observers = it->second;
  }
  Impl* impl = nullptr;
  for (RoWrapper* w : observers) {
    if (w->impl == nullptr || w->impl->ctx != ctx) {
      continue;
    }
    impl = w->impl;
    ComputeRoEnqueue(ctx, w);
  }
  if (impl == nullptr) {
    return false;
  }
  impl->engine.RunPendingJobs();
  return true;
}

void InstallResizeObserverGlobal(JSContext* ctx, JSValue global, Impl& impl)
{
  EnsureResizeObserverClassRegistered(JS_GetRuntime(ctx));
  impl.resize_observer_proto = JS_NewObject(ctx);
  JS_SetPropertyStr(
      ctx, impl.resize_observer_proto, "observe", JS_NewCFunction(ctx, RoObserve, "observe", 1));
  JS_SetPropertyStr(ctx,
                    impl.resize_observer_proto,
                    "unobserve",
                    JS_NewCFunction(ctx, RoUnobserve, "unobserve", 1));
  JS_SetPropertyStr(ctx,
                    impl.resize_observer_proto,
                    "disconnect",
                    JS_NewCFunction(ctx, RoDisconnect, "disconnect", 0));
  JS_SetPropertyStr(ctx,
                    impl.resize_observer_proto,
                    "takeRecords",
                    JS_NewCFunction(ctx, RoTakeRecords, "takeRecords", 0));
  JSValue ctor = JS_NewCFunction2(
      ctx, ResizeObserverConstructor, "ResizeObserver", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, ctor, "prototype", JS_DupValue(ctx, impl.resize_observer_proto));
  JS_SetPropertyStr(ctx, impl.resize_observer_proto, "constructor", JS_DupValue(ctx, ctor));
  JS_SetPropertyStr(ctx, global, "ResizeObserver", ctor);
}

void ForgetResizeObserverRuntime(JSRuntime* rt)
{
  std::lock_guard<std::mutex> lock(g_resize_observer_class_mutex);
  g_resize_observer_class_registered.erase(rt);
}

} // namespace neko::javascript
