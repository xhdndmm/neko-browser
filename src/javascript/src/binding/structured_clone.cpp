// HTML structured serialization and deserialization in a single QuickJS realm.
// All graph references are confined to the owning binder thread. No runtime
// bytecode or page-supplied constructors participate in a clone.
#include "binding_internal.h"
#include "iterable.h"

#include <cstdint>
#include <quickjs.h>
#include <unordered_map>

namespace neko::javascript {
namespace {

JSValue CloneError(JSContext* ctx, const char* message = "value is not cloneable")
{
  return ThrowDomException(ctx, "DataCloneError", message);
}

JSValue GetBuiltinGetter(JSContext* ctx, JSValueConst prototype, const char* name)
{
  const auto atom = JS_NewAtom(ctx, name);
  JSPropertyDescriptor desc{};
  const int found = JS_GetOwnProperty(ctx, &desc, prototype, atom);
  JS_FreeAtom(ctx, atom);
  if (found <= 0)
    return found < 0 ? JS_EXCEPTION : JS_UNDEFINED;
  JS_FreeValue(ctx, desc.value);
  JS_FreeValue(ctx, desc.setter);
  return desc.getter;
}

class CloneContext
{
public:
  explicit CloneContext(Impl& impl) : ctx(impl.ctx), builtins(impl.clone_intrinsics) {}
  ~CloneContext()
  {
    for (auto& [_, entry] : seen) {
      JS_FreeValue(ctx, entry.source);
      JS_FreeValue(ctx, entry.copy);
    }
  }
  CloneContext(const CloneContext&) = delete;
  CloneContext& operator=(const CloneContext&) = delete;

  JSValue Clone(JSValueConst source, unsigned depth = 0)
  {
    if (JS_IsSymbol(source))
      return CloneError(ctx);
    if (!JS_IsObject(source))
      return JS_DupValue(ctx, source);
    if (const auto it = seen.find(JS_VALUE_GET_PTR(source)); it != seen.end())
      return JS_DupValue(ctx, it->second.copy);
    // Bound the native stack as well as allocations made by accessor-created
    // object graphs. A repeated edge above does not increase the graph size.
    if (depth >= 128 || seen.size() >= 65536)
      return CloneError(ctx, "structured clone exceeds the graph limit");
    if (JS_IsArray(source) || JS_GetClassID(source) == JS_GetClassID(builtins))
      return CloneProperties(source, depth);
    LocalValue copy(ctx, CloneBuiltin(source, depth));
    if (copy.failed())
      return JS_EXCEPTION;
    Remember(source, copy.get());
    return copy.release();
  }

private:
  // Getters can synthesize short-lived objects. Hold both sides, otherwise a
  // later allocation can reuse an earlier source address during the walk.
  struct Entry
  {
    JSValue source;
    JSValue copy;
  };
  JSContext* ctx;
  JSValueConst builtins;
  std::unordered_map<void*, Entry> seen;

  void Remember(JSValueConst source, JSValueConst copy)
  {
    seen.emplace(JS_VALUE_GET_PTR(source), Entry{JS_DupValue(ctx, source), JS_DupValue(ctx, copy)});
  }

  JSValue Read(const char* key, JSValueConst source) const
  {
    LocalValue function(ctx, JS_GetPropertyStr(ctx, builtins, key));
    if (function.failed())
      return JS_EXCEPTION;
    return JS_Call(ctx, function.get(), source, 0, nullptr);
  }

  JSValue InvalidView() const
  {
    if (JS_HasException(ctx))
      JS_FreeValue(ctx, JS_GetException(ctx));
    return CloneError(ctx, "detached or invalid buffer view");
  }

  JSValue CloneBuiltin(JSValueConst source, unsigned depth)
  {
    if (JS_IsDate(source)) {
      LocalValue time(ctx, Read("getTime", source));
      double millis = 0;
      if (time.failed() || JS_ToFloat64(ctx, &millis, time.get()) < 0)
        return JS_EXCEPTION;
      return JS_NewDate(ctx, millis);
    }
    if (JS_IsArrayBuffer(source)) {
      std::size_t size = 0;
      const auto* data = JS_GetArrayBuffer(ctx, &size, source);
      if (!data && JS_HasException(ctx))
        return InvalidView();
      // Copy immediately. Calling JS while holding the pointer could detach it.
      return JS_NewArrayBufferCopy(ctx, data, size);
    }
    if (JS_IsDataView(source)) {
      LocalValue buffer(ctx, Read("buffer", source));
      if (buffer.failed())
        return InvalidView();
      LocalValue offset(ctx, Read("byteOffset", source));
      if (offset.failed())
        return InvalidView();
      LocalValue length(ctx, Read("byteLength", source));
      if (length.failed())
        return InvalidView();
      LocalValue copy(ctx, Clone(buffer.get(), depth + 1));
      if (copy.failed())
        return JS_EXCEPTION;
      LocalValue constructor(ctx, JS_GetPropertyStr(ctx, builtins, "DataView"));
      JSValue args[] = {copy.get(), offset.get(), length.get()};
      return JS_CallConstructor(ctx, constructor.get(), 3, args);
    }
    if (const int type = JS_GetTypedArrayType(source); type >= 0) {
      std::size_t offset = 0, length = 0, width = 0;
      LocalValue buffer(ctx, JS_GetTypedArrayBuffer(ctx, source, &offset, &length, &width));
      if (buffer.failed() || width == 0)
        return InvalidView();
      LocalValue copy(ctx, Clone(buffer.get(), depth + 1));
      if (copy.failed())
        return JS_EXCEPTION;
      JSValue args[] = {copy.get(),
                        JS_NewInt64(ctx, static_cast<int64_t>(offset)),
                        JS_NewInt64(ctx, static_cast<int64_t>(length / width))};
      return JS_NewTypedArray(ctx, 3, args, static_cast<JSTypedArrayEnum>(type));
    }
    return CloneError(ctx);
  }

  JSValue CloneProperties(JSValueConst source, unsigned depth)
  {
    const bool array = JS_IsArray(source);
    LocalValue copy(ctx, array ? JS_NewArray(ctx) : JS_NewObject(ctx));
    if (copy.failed())
      return JS_EXCEPTION;
    Remember(source, copy.get());
    if (array) {
      int64_t length = 0;
      if (JS_GetLength(ctx, source, &length) < 0 || JS_SetLength(ctx, copy.get(), length) < 0)
        return JS_EXCEPTION;
    }
    JSPropertyEnum* props = nullptr;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &count, source, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) <
        0)
      return JS_EXCEPTION;
    const bool success = CopyProperties(source, copy.get(), props, count, depth);
    JS_FreePropertyEnum(ctx, props, count);
    return success ? copy.release() : JS_EXCEPTION;
  }

  bool CopyProperties(JSValueConst source,
                      JSValueConst copy,
                      const JSPropertyEnum* props,
                      uint32_t count,
                      unsigned depth)
  {
    for (uint32_t i = 0; i < count; ++i) {
      const auto key = props[i].atom;
      // A preceding getter can delete a later property. Do not pick up an
      // inherited replacement, or trigger prototype setters on the result.
      const int own = JS_GetOwnProperty(ctx, nullptr, source, key);
      if (own < 0)
        return false;
      if (!own)
        continue;
      LocalValue value(ctx, JS_GetProperty(ctx, source, key));
      if (value.failed())
        return false;
      LocalValue item(ctx, Clone(value.get(), depth + 1));
      if (item.failed() ||
          JS_DefinePropertyValue(ctx, copy, key, item.release(), JS_PROP_C_W_E | JS_PROP_THROW) < 0)
        return false;
    }
    return true;
  }
};

JSValue StructuredClone(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, JS_UNDEFINED);
  if (!impl || argc < 1)
    return JS_ThrowTypeError(ctx, "structuredClone requires a value");
  return CloneScriptValue(*impl, argv[0]);
}

} // namespace

JSValue CloneScriptValue(Impl& impl, JSValueConst value)
{
  return CloneContext(impl).Clone(value);
}

void InstallStructuredClone(Impl& impl, JSValue global)
{
  JSContext* ctx = impl.ctx;
  JSValue builtins = impl.clone_intrinsics = JS_NewObjectProto(ctx, JS_NULL);
  LocalValue date(ctx, JS_GetPropertyStr(ctx, global, "Date"));
  LocalValue date_proto(ctx, JS_GetPropertyStr(ctx, date.get(), "prototype"));
  JS_SetPropertyStr(ctx, builtins, "getTime", JS_GetPropertyStr(ctx, date_proto.get(), "getTime"));
  LocalValue view(ctx, JS_GetPropertyStr(ctx, global, "DataView"));
  LocalValue view_proto(ctx, JS_GetPropertyStr(ctx, view.get(), "prototype"));
  for (const auto* key : {"buffer", "byteOffset", "byteLength"})
    JS_SetPropertyStr(ctx, builtins, key, GetBuiltinGetter(ctx, view_proto.get(), key));
  JS_SetPropertyStr(ctx, builtins, "DataView", view.release());
  JS_SetPropertyStr(
      ctx, global, "structuredClone", JS_NewCFunction(ctx, StructuredClone, "structuredClone", 1));
}
} // namespace neko::javascript
