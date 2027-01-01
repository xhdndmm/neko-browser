// neko::javascript DOM bindings — minimal HTML Canvas 2D support.

#include "neko/css/color.h"

#include "binding_internal.h"

#include <array>
#include <cmath>
#include <quickjs.h>
#include <string>

namespace neko::javascript {

namespace {

JSClassID g_canvas_class_id = 0;

struct CanvasContextWrapper
{
  Impl* impl = nullptr;
  dom::Element* canvas = nullptr;
  css::Color fill_style{0, 0, 0, 255};
  std::string fill_style_text = "#000000";
};

void CanvasFinalizer(JSRuntime*, JSValue object)
{
  delete static_cast<CanvasContextWrapper*>(JS_GetOpaque(object, g_canvas_class_id));
}

CanvasContextWrapper* UnwrapCanvasContext(JSValueConst value)
{
  return static_cast<CanvasContextWrapper*>(JS_GetOpaque(value, g_canvas_class_id));
}

// Minimal WebGL1/WebGL2 surface (NOT IMPLEMENTED rendering: the software
// rasterizer has no GL pipeline).  Fingerprint/anti-bot collectors call
// canvas.getContext('webgl'), getParameter(VENDOR/RENDERER/VERSION) and
// getExtension('WEBGL_debug_renderer_info') unconditionally; returning null
// (the old stub) both crashed such scripts and was itself a headless tell.
// The reported strings are a software rasterizer's, matching the engine's
// CPU attributes -- no GPU identity is claimed.  Drawing calls are absent
// on purpose: a page that needs real GL fails loudly instead of silently
// painting nothing.
struct WebGLContextWrapper
{
  Impl* impl = nullptr;
  dom::Element* canvas = nullptr;
  bool webgl2 = false;
};

JSClassID g_webgl_class_id = 0;

void WebGLFinalizer(JSRuntime*, JSValue object)
{
  delete static_cast<WebGLContextWrapper*>(JS_GetOpaque(object, g_webgl_class_id));
}

WebGLContextWrapper* UnwrapWebGLContext(JSValueConst value)
{
  return static_cast<WebGLContextWrapper*>(JS_GetOpaque(value, g_webgl_class_id));
}

// WebGL parameter table (WebGL 1.0 §6.4 / WebGL2 §7.x).  Values describe a
// software implementation: modest limits, no extensions beyond the debug
// renderer-info query every desktop Chrome exposes.
struct WebGLParam
{
  std::int64_t pname;
  bool is_string;
  const char* string_value;
  double number_value;
};

constexpr std::array<WebGLParam, 24> kWebGLParams = {{
    {0x1F00, true, "WebKit", 0},                    // VENDOR
    {0x1F01, true, "WebKit", 0},                    // RENDERER
    {0x1F02, true, "WebGL 1.0", 0},                 // VERSION
    {0x8B8C, true, "WebGL GLSL ES 1.0", 0},         // SHADING_LANGUAGE_VERSION
    {0x0D33, false, nullptr, 16384},                // MAX_TEXTURE_SIZE
    {0x851C, false, nullptr, 16384},                // MAX_CUBE_MAP_TEXTURE_SIZE
    {0x84E8, false, nullptr, 16},                   // MAX_TEXTURE_IMAGE_UNITS
    {0x8872, false, nullptr, 16},                   // MAX_VERTEX_TEXTURE_IMAGE_UNITS
    {0x84E9, false, nullptr, 8},                    // MAX_COMBINED_TEXTURE_IMAGE_UNITS
    {0x0D77, false, nullptr, 16},                   // MAX_VERTEX_ATTRIBS
    {0x8DFB, false, nullptr, 224},                  // MAX_VERTEX_UNIFORM_COMPONENTS
    {0x8DFC, false, nullptr, 224},                  // MAX_FRAGMENT_UNIFORM_COMPONENTS
    {0x8869, false, nullptr, 16},                   // MAX_DRAW_BUFFERS (WebGL2)
    {0x0D3A, false, nullptr, 1024},                 // MAX_VIEWPORT_DIMS (x, first comp only)
    {0x9245, false, nullptr, 256},                  // MAX_COLOR_ATTACHMENTS (WebGL2)
    {0x8D71, false, nullptr, 24},                   // MAX_COLOR_TEXTURE_SAMPLES not real; see below
    {0x1F03, true, "WebGL", 0},                     // EXTENSIONS placeholder (real list via getSupportedExtensions)
    {0x8B4D, false, nullptr, 16},                   // MAX_VERTEX_UNIFORM_VECTORS
    {0x8B4A, false, nullptr, 16},                   // MAX_FRAGMENT_UNIFORM_VECTORS
    {0x25B1, false, nullptr, 2},                    // MAX_TEXTURE_MAX_ANISOTROPY_EXT (approx)
    {0x0BE2, false, nullptr, 0},                    // ACTIVE_UNIFORMS
    {0x0B94, false, nullptr, 0},                    // CURRENT_PROGRAM
    {0x84C3, false, nullptr, 0},                    // TEXTURE_BINDING_2D
    {0x8892, false, nullptr, 0},                    // ARRAY_BUFFER_BINDING
}};

JSValue WebGLGetParameter(JSContext* ctx, JSValueConst this_value, int argc, JSValueConst* argv)
{
  WebGLContextWrapper* wrapper = UnwrapWebGLContext(this_value);
  if (wrapper == nullptr) {
    return JS_ThrowTypeError(ctx, "invalid WebGLRenderingContext");
  }
  if (argc < 1) {
    return JS_UNDEFINED;
  }
  std::int64_t pname = 0;
  if (JS_ToInt64(ctx, &pname, argv[0]) < 0) {
    JS_FreeValue(ctx, JS_GetException(ctx));
    return JS_UNDEFINED;
  }
  // WEBGL_debug_renderer_info masks.
  if (pname == 0x9246) { // UNMASKED_VENDOR_WEBGL
    return JS_NewString(ctx, "Google Inc. (Neko)");
  }
  if (pname == 0x9247) { // UNMASKED_RENDERER_WEBGL
    return JS_NewString(ctx, "ANGLE (Neko, SwiftShader-style software renderer)");
  }
  if (pname == 0x0D3A) { // MAX_VIEWPORT_DIMS: Int32Array[2] in spec; scalar first value here.
    JSValue dims = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, dims, 0, JS_NewInt64(ctx, 16384));
    JS_SetPropertyUint32(ctx, dims, 1, JS_NewInt64(ctx, 16384));
    return dims;
  }
  for (const WebGLParam& param : kWebGLParams) {
    if (param.pname == pname) {
      if (param.is_string) {
        return JS_NewString(ctx, param.string_value);
      }
      // The numeric params are all integral WebGL constants (see
      // kWebGLParams); the double field exists because the same table also
      // serves the float-typed accessors.
      return JS_NewInt64(ctx, static_cast<std::int64_t>(param.number_value));
    }
  }
  return JS_NULL;
}

JSValue WebGLGetExtension(JSContext* ctx, JSValueConst this_value, int argc, JSValueConst* argv)
{
  WebGLContextWrapper* wrapper = UnwrapWebGLContext(this_value);
  if (wrapper == nullptr) {
    return JS_ThrowTypeError(ctx, "invalid WebGLRenderingContext");
  }
  if (argc < 1) {
    return JS_NULL;
  }
  bool ok = false;
  const std::string name = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  if (name != "WEBGL_debug_renderer_info") {
    return JS_NULL;
  }
  // Every desktop Chrome exposes this extension object; its constants are
  // read back through getParameter above.
  JSValue ext = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, ext, "UNMASKED_VENDOR_WEBGL", JS_NewInt64(ctx, 0x9246));
  JS_SetPropertyStr(ctx, ext, "UNMASKED_RENDERER_WEBGL", JS_NewInt64(ctx, 0x9247));
  return ext;
}

JSValue WebGLGetSupportedExtensions(JSContext* ctx,
                                    JSValueConst this_value,
                                    int /*argc*/,
                                    JSValueConst* /*argv*/)
{
  WebGLContextWrapper* wrapper = UnwrapWebGLContext(this_value);
  if (wrapper == nullptr) {
    return JS_ThrowTypeError(ctx, "invalid WebGLRenderingContext");
  }
  JSValue names = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, names, 0, JS_NewString(ctx, "WEBGL_debug_renderer_info"));
  return names;
}

JSValue CanvasGetContext(JSContext* ctx, JSValueConst this_value, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_value);
  dom::Element* canvas = AsElement(UnwrapNode(ctx, this_value));
  if (impl == nullptr || canvas == nullptr || canvas->tag_name() != "canvas") {
    return JS_ThrowTypeError(ctx, "getContext called on incompatible receiver");
  }
  if (argc < 1) {
    return JS_NULL;
  }
  bool ok = false;
  const std::string type = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  const bool is_webgl = type.rfind("webgl", 0) == 0;
  if (is_webgl) {
    // One context mode per canvas (HTML spec): a second, different mode
    // request returns null.
    const bool want2 = type == "webgl2" || type == "webgl2-experimental";
    const auto kind_it = impl->canvas_webgl_kinds.find(canvas);
    if (kind_it != impl->canvas_webgl_kinds.end()) {
      const bool have2 = kind_it->second == "webgl2";
      if (have2 != want2) {
        return JS_NULL;
      }
      const auto existing = impl->canvas_contexts.find(canvas);
      return existing != impl->canvas_contexts.end() ? JS_DupValue(ctx, existing->second)
                                                     : JS_NULL;
    }
    const auto existing2d = impl->canvas_contexts.find(canvas);
    if (existing2d != impl->canvas_contexts.end()) {
      return JS_NULL; // already a 2d context
    }
    auto* wrapper = new WebGLContextWrapper{impl, canvas, want2};
    JSValue object =
        JS_NewObjectProtoClass(ctx, want2 ? impl->webgl2_proto : impl->webgl_proto, g_webgl_class_id);
    if (JS_IsException(object)) {
      delete wrapper;
      return object;
    }
    JS_SetOpaque(object, wrapper);
    impl->canvas_contexts.emplace(canvas, JS_DupValue(ctx, object));
    impl->canvas_webgl_kinds.emplace(canvas, want2 ? "webgl2" : "webgl");
    return object;
  }
  if (type != "2d") {
    return JS_NULL;
  }
  const auto kind_it = impl->canvas_webgl_kinds.find(canvas);
  if (kind_it != impl->canvas_webgl_kinds.end()) {
    return JS_NULL; // already a WebGL context
  }
  const auto existing = impl->canvas_contexts.find(canvas);
  if (existing != impl->canvas_contexts.end()) {
    return JS_DupValue(ctx, existing->second);
  }
  auto* wrapper = new CanvasContextWrapper{impl, canvas};
  JSValue object = JS_NewObjectProtoClass(ctx, impl->canvas_2d_proto, g_canvas_class_id);
  if (JS_IsException(object)) {
    delete wrapper;
    return object;
  }
  JS_SetOpaque(object, wrapper);
  impl->canvas_contexts.emplace(canvas, JS_DupValue(ctx, object));
  return object;
}

JSValue CanvasGetFillStyle(JSContext* ctx, JSValueConst this_value)
{
  CanvasContextWrapper* wrapper = UnwrapCanvasContext(this_value);
  if (wrapper == nullptr) {
    return JS_ThrowTypeError(ctx, "invalid CanvasRenderingContext2D");
  }
  return JS_NewString(ctx, wrapper->fill_style_text.c_str());
}

JSValue CanvasSetFillStyle(JSContext* ctx, JSValueConst this_value, JSValueConst value)
{
  CanvasContextWrapper* wrapper = UnwrapCanvasContext(this_value);
  if (wrapper == nullptr) {
    return JS_ThrowTypeError(ctx, "invalid CanvasRenderingContext2D");
  }
  bool ok = false;
  const std::string text = ArgString(ctx, value, &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  const std::optional<css::Color> color = css::ParseColor(text);
  if (color.has_value()) {
    wrapper->fill_style = *color;
    wrapper->fill_style_text = text;
  }
  return JS_UNDEFINED;
}

JSValue CanvasFillRect(JSContext* ctx, JSValueConst this_value, int argc, JSValueConst* argv)
{
  CanvasContextWrapper* wrapper = UnwrapCanvasContext(this_value);
  if (wrapper == nullptr || wrapper->impl == nullptr || wrapper->canvas == nullptr) {
    return JS_ThrowTypeError(ctx, "invalid CanvasRenderingContext2D");
  }
  if (argc < 4) {
    return JS_UNDEFINED;
  }
  std::array<double, 4> values{};
  for (int index = 0; index < 4; ++index) {
    if (JS_ToFloat64(ctx, &values[static_cast<std::size_t>(index)], argv[index]) < 0) {
      return JS_EXCEPTION;
    }
    if (!std::isfinite(values[static_cast<std::size_t>(index)])) {
      return JS_UNDEFINED;
    }
  }
  if (wrapper->impl->apis.canvas_fill_rect) {
    const css::Color color = wrapper->fill_style;
    wrapper->impl->apis.canvas_fill_rect(*wrapper->canvas,
                                         values[0],
                                         values[1],
                                         values[2],
                                         values[3],
                                         {color.r, color.g, color.b, color.a});
  }
  return JS_UNDEFINED;
}

} // namespace

std::mutex g_canvas_class_mutex;
std::unordered_set<JSRuntime*> g_canvas_class_registered;

void EnsureCanvasClassRegistered(JSRuntime* runtime)
{
  std::lock_guard<std::mutex> lock(g_canvas_class_mutex);
  if (g_canvas_class_id == 0) {
    EnsureNativeClassId(runtime, g_canvas_class_id);
  }
  if (g_webgl_class_id == 0) {
    JS_NewClassID(runtime, &g_webgl_class_id);
  }
  // A reused JSRuntime address must not skip registration (see
  // xhr_binding.cpp); JS_IsRegisteredClass is the authoritative check.
  if (!JS_IsRegisteredClass(runtime, g_canvas_class_id)) {
    JSClassDef definition{};
    definition.class_name = "CanvasRenderingContext2D";
    definition.finalizer = CanvasFinalizer;
    JS_NewClass(runtime, g_canvas_class_id, &definition);
  }
  if (!JS_IsRegisteredClass(runtime, g_webgl_class_id)) {
    JSClassDef definition{};
    definition.class_name = "WebGLRenderingContext";
    definition.finalizer = WebGLFinalizer;
    JS_NewClass(runtime, g_webgl_class_id, &definition);
  }
}

#include "generated/canvas_binding_generated.inc"

void DefineCanvasPrototype(JSContext* ctx, Impl& impl)
{
  impl.canvas_2d_proto = JS_NewObject(ctx);
  impl.webgl_proto = JS_NewObject(ctx);
  impl.webgl2_proto = JS_NewObjectProto(ctx, impl.webgl_proto);
  const auto install_gl = [&ctx](JSValue proto) {
    JS_SetPropertyStr(
        ctx, proto, "getParameter", JS_NewCFunction(ctx, WebGLGetParameter, "getParameter", 1));
    JS_SetPropertyStr(
        ctx, proto, "getExtension", JS_NewCFunction(ctx, WebGLGetExtension, "getExtension", 1));
    JS_SetPropertyStr(ctx,
                      proto,
                      "getSupportedExtensions",
                      JS_NewCFunction(ctx, WebGLGetSupportedExtensions, "getSupportedExtensions", 0));
    // GLenum constants fingerprint code reads off the context object
    // (gl.VERSION, gl.MAX_TEXTURE_SIZE, ...).  Values mirror kWebGLParams.
    const std::pair<const char*, std::int64_t> enums[] = {
        {"VERSION", 0x1F02},           {"VENDOR", 0x1F00},            {"RENDERER", 0x1F01},
        {"SHADING_LANGUAGE_VERSION", 0x8B8C}, {"MAX_TEXTURE_SIZE", 0x0D33},
        {"MAX_CUBE_MAP_TEXTURE_SIZE", 0x851C},   {"MAX_TEXTURE_IMAGE_UNITS", 0x84E8},
        {"MAX_VERTEX_TEXTURE_IMAGE_UNITS", 0x8872},
        {"MAX_COMBINED_TEXTURE_IMAGE_UNITS", 0x84E9},
        {"MAX_VERTEX_ATTRIBS", 0x0D77}, {"MAX_VERTEX_UNIFORM_COMPONENTS", 0x8DFB},
        {"MAX_FRAGMENT_UNIFORM_COMPONENTS", 0x8DFC}, {"MAX_VIEWPORT_DIMS", 0x0D3A},
        {"MAX_DRAW_BUFFERS", 0x8869}, {"MAX_COLOR_ATTACHMENTS", 0x9245},
        {"MAX_VERTEX_UNIFORM_VECTORS", 0x8B4D}, {"MAX_FRAGMENT_UNIFORM_VECTORS", 0x8B4A},
        {"ACTIVE_UNIFORMS", 0x0BE2}, {"CURRENT_PROGRAM", 0x0B94},
    };
    for (const auto& entry : enums) {
      JS_SetPropertyStr(ctx, proto, entry.first, JS_NewInt64(ctx, entry.second));
    }
  };
  install_gl(impl.webgl_proto);
  // WebGL2RenderingContext inherits the WebGL1 methods through the prototype
  // chain (impl.webgl2_proto's proto is webgl_proto), like the real IDL.
  JS_SetPropertyStr(ctx,
                    impl.html_canvas_element_proto,
                    "getContext",
                    JS_NewCFunction(ctx, CanvasGetContext, "getContext", 1));
  JS_SetPropertyStr(
      ctx, impl.canvas_2d_proto, "fillRect", JS_NewCFunction(ctx, CanvasFillRect, "fillRect", 4));

  DefineGeneratedCanvasBindingCanvas2dProto(ctx, impl);
}

} // namespace neko::javascript
