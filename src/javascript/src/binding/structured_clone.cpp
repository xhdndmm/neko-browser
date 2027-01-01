// HTML structured serialization and deserialization in a single QuickJS realm.
// All graph references are confined to the owning binder thread. No runtime
// bytecode or page-supplied constructors participate in a clone.
#include "binding_internal.h"
#include "iterable.h"

#include <cstdint>
#include <cstring>
#include <quickjs.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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

constexpr std::pair<const char*, char> kRegExpFlags[] = {{"hasIndices", 'd'},
                                                         {"global", 'g'},
                                                         {"ignoreCase", 'i'},
                                                         {"multiline", 'm'},
                                                         {"dotAll", 's'},
                                                         {"unicode", 'u'},
                                                         {"unicodeSets", 'v'},
                                                         {"sticky", 'y'}};

// The intrinsic forEach supplies (value, key). Snapshot references before
// cloning any keys or values, whose getters can change the collection.
JSValue
SaveEntry(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int map, JSValueConst* data)
{
  int64_t length = 0;
  if (argc < 2 || JS_GetLength(ctx, data[0], &length) < 0)
    return JS_EXCEPTION;
  if (length >= (map ? 131072 : 65536))
    return CloneError(ctx, "too many collection entries");
  for (int i = map; i >= 0; --i)
    if (JS_DefinePropertyValueUint32(ctx,
                                     data[0],
                                     static_cast<uint32_t>(length++),
                                     JS_DupValue(ctx, argv[i]),
                                     JS_PROP_C_W_E | JS_PROP_THROW) < 0)
      return JS_EXCEPTION;
  return JS_UNDEFINED;
}

class CloneContext
{
public:
  explicit CloneContext(Impl& impl) : ctx(impl.ctx), builtins(impl.clone_intrinsics) {}
  ~CloneContext()
  {
    for (auto buffer : transfers)
      JS_FreeValue(ctx, buffer);
    for (auto& [_, entry] : seen) {
      JS_FreeValue(ctx, entry.source);
      JS_FreeValue(ctx, entry.copy);
    }
  }
  CloneContext(const CloneContext&) = delete;
  CloneContext& operator=(const CloneContext&) = delete;

  JSValue Run(JSValueConst source, JSValueConst transfer)
  {
    if (JS_IsUndefined(transfer))
      return Clone(source);
    if (!VisitSequence(ctx, transfer, [&](JSValueConst item) {
          if (!JS_IsObject(item)) {
            JS_ThrowTypeError(ctx, "transfer entries must be objects");
            return false;
          }
          transfers.push_back(JS_DupValue(ctx, item));
          return true;
        }))
      return JS_EXCEPTION;
    std::unordered_set<void*> unique;
    for (auto item : transfers) {
      if (!JS_IsArrayBuffer(item) || JS_IsImmutableArrayBuffer(item) != 0 ||
          !unique.insert(JS_VALUE_GET_PTR(item)).second)
        return CloneError(ctx, "invalid or duplicate transfer");
    }
    LocalValue result(ctx, Clone(source));
    if (result.failed())
      return JS_EXCEPTION;
    // Getters may have changed or detached a source while walking the graph.
    // Revalidate all transfers and capture their final bytes before detaching
    // any of them. No user code runs between this pass and detachment.
    for (auto buffer : transfers) {
      size_t size = 0;
      const auto* bytes = JS_GetArrayBuffer(ctx, &size, buffer);
      if (!bytes && JS_HasException(ctx))
        return InvalidView();
      const auto it = seen.find(JS_VALUE_GET_PTR(buffer));
      if (it == seen.end())
        continue;
      size_t copied_size = 0;
      auto* copy = JS_GetArrayBuffer(ctx, &copied_size, it->second.copy);
      if (size != copied_size || (!copy && JS_HasException(ctx)))
        return InvalidView();
      if (size > 0)
        std::memcpy(copy, bytes, size);
    }
    for (auto buffer : transfers)
      JS_DetachArrayBuffer(ctx, buffer);
    return result.release();
  }

private:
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
    if (JS_IsMap(source) || JS_IsSet(source))
      return CloneCollection(source, depth);
    LocalValue copy(ctx, CloneBuiltin(source, depth));
    if (copy.failed())
      return JS_EXCEPTION;
    Remember(source, copy.get());
    return copy.release();
  }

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
  std::vector<JSValue> transfers;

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
    if (JS_IsRegExp(source))
      return CloneRegExp(source);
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

  JSValue CloneRegExp(JSValueConst source) const
  {
    LocalValue pattern(ctx, Read("source", source));
    if (pattern.failed())
      return JS_EXCEPTION;
    // RegExp.prototype.flags itself looks up properties on the receiver.
    std::string flags;
    for (const auto& [key, letter] : kRegExpFlags) {
      LocalValue getter(ctx, JS_GetPropertyStr(ctx, builtins, key));
      if (JS_IsUndefined(getter.get()))
        continue; // Flags not provided by this QuickJS build.
      LocalValue enabled(ctx, JS_Call(ctx, getter.get(), source, 0, nullptr));
      if (enabled.failed())
        return JS_EXCEPTION;
      if (JS_ToBool(ctx, enabled.get()))
        flags.push_back(letter);
    }
    LocalValue constructor(ctx, JS_GetPropertyStr(ctx, builtins, "RegExp"));
    LocalValue options(ctx, JS_NewStringLen(ctx, flags.data(), flags.size()));
    if (options.failed())
      return JS_EXCEPTION;
    JSValue args[] = {pattern.get(), options.get()};
    return JS_CallConstructor(ctx, constructor.get(), 2, args);
  }

  JSValue CloneCollection(JSValueConst source, unsigned depth)
  {
    const bool map = JS_IsMap(source);
    LocalValue constructor(ctx, JS_GetPropertyStr(ctx, builtins, map ? "Map" : "Set"));
    LocalValue copy(ctx, JS_CallConstructor(ctx, constructor.get(), 0, nullptr));
    if (copy.failed())
      return JS_EXCEPTION;
    Remember(source, copy.get());
    LocalValue entries(ctx, JS_NewArray(ctx));
    if (entries.failed())
      return JS_EXCEPTION;
    JSValue data = entries.get();
    LocalValue callback(ctx, JS_NewCFunctionData(ctx, SaveEntry, 2, map ? 1 : 0, 1, &data));
    if (callback.failed())
      return JS_EXCEPTION;
    JSValue argument = callback.get();
    LocalValue for_each(ctx, JS_GetPropertyStr(ctx, builtins, map ? "mapForEach" : "setForEach"));
    LocalValue result(ctx, JS_Call(ctx, for_each.get(), source, 1, &argument));
    int64_t length = 0;
    if (result.failed() || JS_GetLength(ctx, entries.get(), &length) < 0)
      return JS_EXCEPTION;
    LocalValue insert(ctx, JS_GetPropertyStr(ctx, builtins, map ? "set" : "add"));
    for (uint32_t i = 0; i < static_cast<uint32_t>(length);) {
      LocalValue key(ctx, JS_GetPropertyUint32(ctx, entries.get(), i++));
      LocalValue cloned_key(ctx, Clone(key.get(), depth + 1));
      if (cloned_key.failed())
        return JS_EXCEPTION;
      LocalValue value(ctx, map ? JS_GetPropertyUint32(ctx, entries.get(), i++) : JS_UNDEFINED);
      LocalValue cloned_value(ctx, Clone(value.get(), depth + 1));
      if (cloned_value.failed())
        return JS_EXCEPTION;
      JSValue args[] = {cloned_key.get(), cloned_value.get()};
      LocalValue inserted(ctx, JS_Call(ctx, insert.get(), copy.get(), map ? 2 : 1, args));
      if (inserted.failed())
        return JS_EXCEPTION;
    }
    return copy.release();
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
  if (argc < 2 || JS_IsUndefined(argv[1]) || JS_IsNull(argv[1]))
    return CloneScriptValue(*impl, argv[0]);
  if (!JS_IsObject(argv[1]))
    return JS_ThrowTypeError(ctx, "structuredClone options must be an object");
  LocalValue transfer(ctx, JS_GetPropertyStr(ctx, argv[1], "transfer"));
  if (transfer.failed())
    return JS_EXCEPTION;
  return CloneScriptValue(*impl, argv[0], transfer.get());
}

} // namespace

JSValue CloneScriptValue(Impl& impl, JSValueConst value, JSValueConst transfer)
{
  return CloneContext(impl).Run(value, transfer);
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
  LocalValue regexp(ctx, JS_GetPropertyStr(ctx, global, "RegExp"));
  LocalValue regexp_prototype(ctx, JS_GetPropertyStr(ctx, regexp.get(), "prototype"));
  JS_SetPropertyStr(
      ctx, builtins, "source", GetBuiltinGetter(ctx, regexp_prototype.get(), "source"));
  for (const auto& flag : kRegExpFlags)
    JS_SetPropertyStr(
        ctx, builtins, flag.first, GetBuiltinGetter(ctx, regexp_prototype.get(), flag.first));
  JS_SetPropertyStr(ctx, builtins, "RegExp", regexp.release());
  for (const bool map : {true, false}) {
    const char* name = map ? "Map" : "Set";
    LocalValue ctor(ctx, JS_GetPropertyStr(ctx, global, name));
    LocalValue prototype(ctx, JS_GetPropertyStr(ctx, ctor.get(), "prototype"));
    JS_SetPropertyStr(ctx, builtins, name, ctor.release());
    JS_SetPropertyStr(ctx,
                      builtins,
                      map ? "mapForEach" : "setForEach",
                      JS_GetPropertyStr(ctx, prototype.get(), "forEach"));
    const char* insert = map ? "set" : "add";
    JS_SetPropertyStr(ctx, builtins, insert, JS_GetPropertyStr(ctx, prototype.get(), insert));
  }
  JS_SetPropertyStr(
      ctx, global, "structuredClone", JS_NewCFunction(ctx, StructuredClone, "structuredClone", 1));
}
} // namespace neko::javascript
