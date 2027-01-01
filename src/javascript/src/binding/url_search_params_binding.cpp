#include "neko/base/utf8.h"
#include "neko/url/url.h"

#include "binding_internal.h"
#include "iterable.h"
#include "url_search_params_internal.h"

#include <algorithm>
#include <quickjs.h>
#include <string>
#include <utility>
#include <vector>

namespace neko::javascript {
void DefineGeneratedUrlSearchParamsBindingProto(JSContext* ctx, JSValue proto);

namespace {

struct UrlSearchParamsWrapper
{
  StringPairs entries;
  std::optional<url::Url> associated_url;
  // Preserve original query bytes (e.g. %20 vs +) until the first mutation.
  bool changed = false;
};

JSClassID g_url_search_params_class_id = 0;
std::mutex g_url_search_params_class_mutex;
std::unordered_set<JSRuntime*> g_url_search_params_class_registered;

void UrlSearchParamsFinalizer(JSRuntime* /*rt*/, JSValue obj)
{
  delete static_cast<UrlSearchParamsWrapper*>(JS_GetOpaque(obj, g_url_search_params_class_id));
}

UrlSearchParamsWrapper* Unwrap(JSValueConst value)
{
  auto* wrapper =
      static_cast<UrlSearchParamsWrapper*>(JS_GetOpaque(value, g_url_search_params_class_id));
  return wrapper != nullptr ? wrapper : nullptr;
}

void Parse(std::string_view query, UrlSearchParamsWrapper& wrapper)
{
  wrapper.entries.clear();
  while (!query.empty()) {
    const auto end = query.find('&');
    const auto field = query.substr(0, end);
    if (!field.empty()) {
      const auto equals = field.find('=');
      wrapper.entries.emplace_back(url::FormDecodeComponent(field.substr(0, equals)),
                                   equals == std::string_view::npos
                                       ? std::string()
                                       : url::FormDecodeComponent(field.substr(equals + 1)));
    }
    if (end == std::string_view::npos)
      break;
    query.remove_prefix(end + 1);
  }
}

std::string Serialize(const UrlSearchParamsWrapper& wrapper)
{
  std::string output;
  for (const auto& [key, value] : wrapper.entries) {
    if (!output.empty())
      output.push_back('&');
    output += url::FormEncodeComponent(key);
    output.push_back('=');
    output += url::FormEncodeComponent(value);
  }
  return output;
}

JSValue StringValue(JSContext* ctx, std::string_view text)
{
  return JS_NewStringLen(ctx, text.data(), text.size());
}

JSValue NewInstance(JSContext* ctx, UrlSearchParamsWrapper* wrapper, JSValueConst proto)
{
  JSValue object = JS_NewObjectProtoClass(ctx, proto, g_url_search_params_class_id);
  if (JS_IsException(object)) {
    delete wrapper;
    return object;
  }
  JS_SetOpaque(object, wrapper);
  return object;
}

JSValue Constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv)
{
  auto wrapper = std::make_unique<UrlSearchParamsWrapper>();
  if (argc > 0 && JS_IsObject(argv[0])) {
    if (!ReadStringPairs(ctx, argv[0], ToUsvString, wrapper->entries))
      return JS_EXCEPTION;
  } else if (argc > 0 && !JS_IsUndefined(argv[0])) {
    auto input = ToUsvString(ctx, argv[0]);
    if (!input)
      return JS_EXCEPTION;
    std::string_view query = *input;
    if (query.starts_with('?'))
      query.remove_prefix(1);
    Parse(query, *wrapper);
  }
  JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
  if (JS_IsException(proto))
    return JS_EXCEPTION;
  JSValue object = NewInstance(ctx, wrapper.release(), proto);
  JS_FreeValue(ctx, proto);
  return object;
}

JSValue ToString(JSContext* ctx, JSValueConst this_val, int, JSValueConst*)
{
  const auto* wrapper = Unwrap(this_val);
  if (!wrapper)
    return JS_ThrowTypeError(ctx, "illegal invocation");
  return StringValue(ctx, Serialize(*wrapper));
}

JSValue Get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  const auto* wrapper = Unwrap(this_val);
  if (!wrapper || argc < 1)
    return JS_ThrowTypeError(ctx, "get requires a name");
  const auto key = ToUsvString(ctx, argv[0]);
  if (!key)
    return JS_EXCEPTION;
  for (const auto& entry : wrapper->entries)
    if (entry.first == *key)
      return StringValue(ctx, entry.second);
  return JS_NULL;
}

JSValue GetAll(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  const auto* wrapper = Unwrap(this_val);
  if (!wrapper || argc < 1)
    return JS_ThrowTypeError(ctx, "getAll requires a name");
  const auto key = ToUsvString(ctx, argv[0]);
  if (!key)
    return JS_EXCEPTION;
  JSValue array = JS_NewArray(ctx);
  if (JS_IsException(array))
    return JS_EXCEPTION;
  uint32_t index = 0;
  for (const auto& entry : wrapper->entries) {
    if (entry.first == *key &&
        JS_DefinePropertyValueUint32(
            ctx, array, index++, StringValue(ctx, entry.second), JS_PROP_C_W_E) < 0) {
      JS_FreeValue(ctx, array);
      return JS_EXCEPTION;
    }
  }
  return array;
}

JSValue Match(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, bool remove)
{
  auto* wrapper = Unwrap(this_val);
  if (!wrapper || argc < 1)
    return JS_ThrowTypeError(ctx, "expected a parameter name");
  const auto key = ToUsvString(ctx, argv[0]);
  if (!key)
    return JS_EXCEPTION;
  std::optional<std::string> value;
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    value = ToUsvString(ctx, argv[1]);
    if (!value)
      return JS_EXCEPTION;
  }
  const auto matches = [&](const auto& entry) {
    return entry.first == *key && (!value || entry.second == *value);
  };
  auto& entries = wrapper->entries;
  if (!remove)
    return JS_NewBool(ctx, std::any_of(entries.begin(), entries.end(), matches));
  std::erase_if(entries, matches);
  wrapper->changed = true;
  return JS_UNDEFINED;
}

JSValue Has(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return Match(ctx, this_val, argc, argv, false);
}

JSValue Delete(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return Match(ctx, this_val, argc, argv, true);
}

JSValue Append(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* wrapper = Unwrap(this_val);
  if (!wrapper || argc < 2)
    return JS_ThrowTypeError(ctx, "append requires a name and a value");
  auto key = ToUsvString(ctx, argv[0]);
  if (!key)
    return JS_EXCEPTION;
  auto value = ToUsvString(ctx, argv[1]);
  if (!value)
    return JS_EXCEPTION;
  wrapper->entries.emplace_back(std::move(*key), std::move(*value));
  wrapper->changed = true;
  return JS_UNDEFINED;
}

JSValue Set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* wrapper = Unwrap(this_val);
  if (wrapper == nullptr || argc < 2)
    return JS_ThrowTypeError(ctx, "illegal invocation");
  auto key = ToUsvString(ctx, argv[0]);
  if (!key)
    return JS_EXCEPTION;
  auto value = ToUsvString(ctx, argv[1]);
  if (!value)
    return JS_EXCEPTION;
  auto& entries = wrapper->entries;
  const auto matches = [&](const auto& entry) { return entry.first == *key; };
  const auto first = std::find_if(entries.begin(), entries.end(), matches);
  if (first == entries.end()) {
    entries.emplace_back(std::move(*key), std::move(*value));
  } else {
    first->second = std::move(*value);
    entries.erase(std::remove_if(std::next(first), entries.end(), matches), entries.end());
  }
  wrapper->changed = true;
  return JS_UNDEFINED;
}

// USVStrings contain no unpaired surrogates. UTF-16 lexicographic order puts
// supplementary characters (lead surrogate D800..DBFF) before U+E000..FFFF.
bool Utf16Less(std::string_view a, std::string_view b)
{
  std::size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    char32_t x = 0, y = 0;
    base::DecodeUtf8Next(a, i, x);
    base::DecodeUtf8Next(b, j, y);
    if (x == y)
      continue;
    const auto rank = [](char32_t cp) {
      return cp >= 0xE000 && cp <= 0xFFFF ? cp + 0x110000U : cp;
    };
    return rank(x) < rank(y);
  }
  return j < b.size();
}

JSValue Sort(JSContext* ctx, JSValueConst this_val, int, JSValueConst*)
{
  auto* wrapper = Unwrap(this_val);
  if (!wrapper)
    return JS_ThrowTypeError(ctx, "illegal invocation");
  std::stable_sort(
      wrapper->entries.begin(), wrapper->entries.end(), [](const auto& lhs, const auto& rhs) {
        return Utf16Less(lhs.first, rhs.first);
      });
  wrapper->changed = true;
  return JS_UNDEFINED;
}

const StringPairs* Pairs(JSValueConst source)
{
  const auto* wrapper = Unwrap(source);
  return wrapper ? &wrapper->entries : nullptr;
}

JSValue Keys(JSContext* ctx, JSValueConst source, int, JSValueConst*)
{
  return MakePairIterator(ctx, source, Pairs, PairKind::kKey);
}

JSValue Values(JSContext* ctx, JSValueConst source, int, JSValueConst*)
{
  return MakePairIterator(ctx, source, Pairs, PairKind::kValue);
}

JSValue Entries(JSContext* ctx, JSValueConst source, int, JSValueConst*)
{
  return MakePairIterator(ctx, source, Pairs, PairKind::kEntry);
}

JSValue ForEach(JSContext* ctx, JSValueConst source, int argc, JSValueConst* argv)
{
  return ForEachPair(ctx, source, Pairs, argc, argv);
}

JSValue Size(JSContext* ctx, JSValueConst this_val)
{
  auto* wrapper = Unwrap(this_val);
  if (wrapper == nullptr)
    return JS_ThrowTypeError(ctx, "illegal invocation");
  return JS_NewInt64(ctx, static_cast<int64_t>(wrapper->entries.size()));
}

} // namespace

JSValue MakeUrlQueryObject(JSContext* ctx, url::Url value)
{
  auto wrapper = std::make_unique<UrlSearchParamsWrapper>();
  Parse(value.query(), *wrapper);
  wrapper->associated_url.emplace(std::move(value));
  LocalValue proto(ctx, JS_GetClassProto(ctx, g_url_search_params_class_id));
  return NewInstance(ctx, wrapper.release(), proto.get());
}

url::Url& AssociatedUrl(JSValueConst params)
{
  auto& wrapper = *Unwrap(params);
  auto& value = wrapper.associated_url.value();
  if (wrapper.changed) {
    value.SetComponent(url::Url::Component::kSearch, Serialize(wrapper));
    wrapper.changed = false;
  }
  return value;
}

void ResetUrlQueryObject(JSValueConst params)
{
  auto& wrapper = *Unwrap(params);
  Parse(wrapper.associated_url.value().query(), wrapper);
  wrapper.changed = false;
}

void EnsureUrlSearchParamsClassRegistered(JSRuntime* rt)
{
  std::lock_guard<std::mutex> lock(g_url_search_params_class_mutex);
  EnsureNativeClassId(rt, g_url_search_params_class_id);
  // A reused JSRuntime address must not skip registration (see
  // xhr_binding.cpp); JS_IsRegisteredClass is the authoritative check.
  if (!JS_IsRegisteredClass(rt, g_url_search_params_class_id)) {
    JSClassDef definition{};
    definition.class_name = "URLSearchParams";
    definition.finalizer = &UrlSearchParamsFinalizer;
    JS_NewClass(rt, g_url_search_params_class_id, &definition);
  }
}

void ForgetUrlSearchParamsRuntime(JSRuntime* rt)
{
  std::lock_guard<std::mutex> lock(g_url_search_params_class_mutex);
  g_url_search_params_class_registered.erase(rt);
}

void InstallUrlSearchParamsGlobal(JSContext* ctx, JSValue global)
{
  EnsureUrlSearchParamsClassRegistered(JS_GetRuntime(ctx));
  JSValue proto = JS_NewObject(ctx);
  DefineGeneratedUrlSearchParamsBindingProto(ctx, proto);
  JS_SetProperty(
      ctx, proto, ImplFor(ctx, global)->iterator_symbol, JS_GetPropertyStr(ctx, proto, "entries"));

  JSValue ctor = JS_NewCFunction2(ctx, Constructor, "URLSearchParams", 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, ctor, proto);
  JS_SetPropertyStr(ctx, global, "URLSearchParams", ctor);
  JS_SetClassProto(ctx, g_url_search_params_class_id, proto);
}

#include "generated/url_search_params_binding_generated.inc"

} // namespace neko::javascript
