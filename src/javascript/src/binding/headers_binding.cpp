#include "neko/base/string_util.h"
#include "neko/network/http.h"

#include "binding_internal.h"
#include "headers_internal.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace neko::javascript {
void DefineGeneratedHeadersBindingPrototype(JSContext* ctx, JSValue prototype);

std::optional<std::string> ToByteString(JSContext* ctx, JSValueConst value)
{
  std::size_t length = 0;
  const auto* units = JS_ToCStringLenUTF16(ctx, &length, value);
  if (!units)
    return std::nullopt;
  std::string result;
  result.reserve(length);
  for (std::size_t i = 0; i < length; ++i) {
    if (units[i] > 255) {
      JS_FreeCStringUTF16(ctx, units);
      JS_ThrowTypeError(ctx, "Value is outside the ByteString range");
      return std::nullopt;
    }
    result.push_back(static_cast<char>(units[i]));
  }
  JS_FreeCStringUTF16(ctx, units);
  return result;
}

JSValue ByteStringValue(JSContext* ctx, std::string_view bytes)
{
  if (std::all_of(bytes.begin(), bytes.end(), [](unsigned char ch) { return ch < 128; }))
    return JS_NewStringLen(ctx, bytes.empty() ? "" : bytes.data(), bytes.size());
  std::vector<std::uint16_t> units;
  units.reserve(bytes.size());
  for (char ch : bytes)
    units.push_back(static_cast<unsigned char>(ch));
  return JS_NewStringUTF16(ctx, units.data(), units.size());
}

bool NormalizeHeaderValue(std::string& value)
{
  // Fetch trims HTTP whitespace before checking for embedded zeroes or newlines.
  const auto start = value.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) {
    value.clear();
    return true;
  }
  value.resize(value.find_last_not_of(" \t\r\n") + 1);
  value.erase(0, start);
  return value.find_first_of("\r\n\0", 0, 3) == std::string::npos;
}

namespace {

// Maintain the sorted and combined view used by iteration. Set-Cookie
// alone has one entry per line. All values are bytes, including obs-text.
struct HeadersWrapper
{
  StringPairs entries;
  HeaderGuard guard = HeaderGuard::kNone;
};

JSClassID g_headers_class_id = 0;
std::mutex g_headers_class_mutex;

HeadersWrapper* Unwrap(JSValueConst value)
{
  return static_cast<HeadersWrapper*>(JS_GetOpaque(value, g_headers_class_id));
}

const StringPairs* EntriesOf(JSValueConst value)
{
  auto* wrapper = Unwrap(value);
  return wrapper ? &wrapper->entries : nullptr;
}

void HeadersFinalizer(JSRuntime*, JSValue value)
{
  delete Unwrap(value);
}

bool Allowed(HeaderGuard guard, std::string_view name)
{
  return guard != HeaderGuard::kResponse || (name != "set-cookie" && name != "set-cookie2");
}

std::optional<std::string> ReadName(JSContext* ctx, JSValueConst arg)
{
  auto name = ToByteString(ctx, arg);
  if (!name)
    return std::nullopt;
  if (!network::IsValidHeaderFieldName(*name)) {
    JS_ThrowTypeError(ctx, "Invalid header name");
    return std::nullopt;
  }
  return base::ToLower(*name);
}

auto Find(StringPairs& entries, const std::string& name)
{
  return std::ranges::equal_range(entries, name, {}, &StringPairs::value_type::first);
}

enum class Mutation
{
  kAppend,
  kSet,
  kDelete
};

JSValue Change(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv, Mutation op)
{
  auto* wrapper = Unwrap(self);
  if (!wrapper || argc < (op == Mutation::kDelete ? 1 : 2))
    return JS_ThrowTypeError(ctx, "Invalid Headers invocation");
  auto name = ReadName(ctx, argv[0]);
  if (!name)
    return JS_EXCEPTION;
  std::string value;
  if (op != Mutation::kDelete) {
    auto arg = ToByteString(ctx, argv[1]);
    if (!arg)
      return JS_EXCEPTION;
    value = std::move(*arg);
    if (!NormalizeHeaderValue(value))
      return JS_ThrowTypeError(ctx, "Invalid header value");
  }
  if (wrapper->guard == HeaderGuard::kImmutable)
    return JS_ThrowTypeError(ctx, "Headers are immutable");
  if (!Allowed(wrapper->guard, *name))
    return JS_UNDEFINED;
  // Conversions above can run JS. Obtain iterators only after they finish.
  auto& entries = wrapper->entries;
  const auto range = Find(entries, *name);
  if (op == Mutation::kDelete) {
    entries.erase(range.begin(), range.end());
  } else if (op == Mutation::kSet) {
    const auto pos = entries.erase(range.begin(), range.end());
    entries.emplace(pos, std::move(*name), std::move(value));
  } else if (range.empty() || *name == "set-cookie") {
    entries.emplace(range.end(), std::move(*name), std::move(value));
  } else {
    range.front().second += ", " + value;
  }
  return JS_UNDEFINED;
}

JSValue Append(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  return Change(ctx, self, argc, argv, Mutation::kAppend);
}

JSValue Set(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  return Change(ctx, self, argc, argv, Mutation::kSet);
}

JSValue Delete(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  return Change(ctx, self, argc, argv, Mutation::kDelete);
}

JSValue Get(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* wrapper = Unwrap(self);
  if (!wrapper || argc < 1)
    return JS_ThrowTypeError(ctx, "Invalid Headers invocation");
  const auto name = ReadName(ctx, argv[0]);
  if (!name)
    return JS_EXCEPTION;
  const auto range = Find(wrapper->entries, *name);
  if (range.empty())
    return JS_NULL;
  std::string result;
  for (auto it = range.begin(); it != range.end(); ++it) {
    if (it != range.begin())
      result += ", ";
    result += it->second;
  }
  return ByteStringValue(ctx, result);
}

JSValue Has(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* wrapper = Unwrap(self);
  if (!wrapper || argc < 1)
    return JS_ThrowTypeError(ctx, "Invalid Headers invocation");
  const auto name = ReadName(ctx, argv[0]);
  if (!name)
    return JS_EXCEPTION;
  return JS_NewBool(ctx, !Find(wrapper->entries, *name).empty());
}

JSValue GetSetCookie(JSContext* ctx, JSValueConst self, int, JSValueConst*)
{
  auto* wrapper = Unwrap(self);
  if (!wrapper)
    return JS_ThrowTypeError(ctx, "Invalid Headers invocation");
  LocalValue result(ctx, JS_NewArray(ctx));
  if (result.failed())
    return JS_EXCEPTION;
  std::uint32_t i = 0;
  for (const auto& entry : Find(wrapper->entries, "set-cookie")) {
    LocalValue value(ctx, ByteStringValue(ctx, entry.second));
    if (value.failed() ||
        JS_DefinePropertyValueUint32(ctx, result.get(), i++, value.release(), JS_PROP_C_W_E) < 0)
      return JS_EXCEPTION;
  }
  return result.release();
}

JSValue Keys(JSContext* ctx, JSValueConst self, int, JSValueConst*)
{
  return MakePairIterator(ctx, self, EntriesOf, PairKind::kKey, ByteStringValue);
}

JSValue Values(JSContext* ctx, JSValueConst self, int, JSValueConst*)
{
  return MakePairIterator(ctx, self, EntriesOf, PairKind::kValue, ByteStringValue);
}

JSValue Entries(JSContext* ctx, JSValueConst self, int, JSValueConst*)
{
  return MakePairIterator(ctx, self, EntriesOf, PairKind::kEntry, ByteStringValue);
}

JSValue ForEach(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  return ForEachPair(ctx, self, EntriesOf, argc, argv, ByteStringValue);
}

JSValue NewInstance(JSContext* ctx, JSValueConst prototype, StringPairs entries, HeaderGuard guard)
{
  JSValue object = JS_NewObjectProtoClass(ctx, prototype, g_headers_class_id);
  if (!JS_IsException(object))
    JS_SetOpaque(object, new HeadersWrapper{std::move(entries), guard});
  return object;
}

JSValue Constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv)
{
  StringPairs entries;
  if (argc && !ReadHeadersInit(ctx, argv[0], HeaderGuard::kNone, entries))
    return JS_EXCEPTION;
  LocalValue prototype(ctx, JS_GetPropertyStr(ctx, new_target, "prototype"));
  if (prototype.failed())
    return JS_EXCEPTION;
  return NewInstance(ctx, prototype.get(), std::move(entries), HeaderGuard::kNone);
}

} // namespace

bool ReadHeadersInit(JSContext* ctx, JSValueConst init, HeaderGuard guard, StringPairs& entries)
{
  StringPairs input;
  if (!JS_IsUndefined(init) && !ReadStringPairs(ctx, init, ToByteString, input))
    return false;
  for (auto& [name, value] : input) {
    if (!network::IsValidHeaderFieldName(name) || !NormalizeHeaderValue(value)) {
      JS_ThrowTypeError(ctx, "Invalid header name or value");
      return false;
    }
    name = base::ToLower(name);
  }
  std::stable_sort(
      input.begin(), input.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  entries.clear();
  for (auto& pair : input) {
    if (!Allowed(guard, pair.first))
      continue;
    if (!entries.empty() && entries.back().first == pair.first && pair.first != "set-cookie")
      entries.back().second += ", " + pair.second;
    else
      entries.push_back(std::move(pair));
  }
  return true;
}

JSValue MakeHeaders(JSContext* ctx, StringPairs entries, HeaderGuard guard)
{
  LocalValue proto(ctx, JS_GetClassProto(ctx, g_headers_class_id));
  return NewInstance(ctx, proto.get(), std::move(entries), guard);
}

void InstallHeadersGlobal(JSContext* ctx, JSValue global)
{
  JSRuntime* rt = JS_GetRuntime(ctx);
  {
    std::lock_guard lock(g_headers_class_mutex);
    EnsureNativeClassId(rt, g_headers_class_id);
    if (!JS_IsRegisteredClass(rt, g_headers_class_id)) {
      JSClassDef definition{};
      definition.class_name = "Headers";
      definition.finalizer = HeadersFinalizer;
      JS_NewClass(rt, g_headers_class_id, &definition);
    }
  }
  JSValue proto = JS_NewObject(ctx);
  DefineGeneratedHeadersBindingPrototype(ctx, proto);
  JS_SetProperty(
      ctx, proto, ImplFor(ctx, global)->iterator_symbol, JS_GetPropertyStr(ctx, proto, "entries"));
  JSValue ctor = JS_NewCFunction2(ctx, Constructor, "Headers", 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, ctor, proto);
  JS_SetPropertyStr(ctx, global, "Headers", ctor);
  JS_SetClassProto(ctx, g_headers_class_id, proto);
}

#include "generated/headers_binding_generated.inc"

} // namespace neko::javascript
