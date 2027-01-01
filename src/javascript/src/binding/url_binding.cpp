#include "neko/url/url.h"

#include "binding_internal.h"
#include "iterable.h"
#include "url_search_params_internal.h"

#include <array>
#include <mutex>
#include <optional>
#include <string>

namespace neko::javascript {
namespace {

using Part = url::Url::Component;
using ComponentName = std::pair<const char*, Part>;

constexpr std::array<ComponentName, 11> kComponents = {{
    {"href", Part::kHref},
    {"origin", Part::kOrigin},
    {"protocol", Part::kProtocol},
    {"username", Part::kUsername},
    {"password", Part::kPassword},
    {"host", Part::kHost},
    {"hostname", Part::kHostname},
    {"port", Part::kPort},
    {"pathname", Part::kPathname},
    {"search", Part::kSearch},
    {"hash", Part::kHash},
}};

JSClassID g_url_class_id = 0;
std::mutex g_url_class_mutex;

struct UrlWrapper
{
  JSValue params;
};

void Finalize(JSRuntime* rt, JSValue object)
{
  if (auto* wrapper = static_cast<UrlWrapper*>(JS_GetOpaque(object, g_url_class_id))) {
    JS_FreeValueRT(rt, wrapper->params);
    delete wrapper;
  }
}

void Mark(JSRuntime* rt, JSValueConst object, JS_MarkFunc* mark)
{
  if (auto* wrapper = static_cast<UrlWrapper*>(JS_GetOpaque(object, g_url_class_id)))
    JS_MarkValue(rt, wrapper->params, mark);
}

UrlWrapper* Unwrap(JSContext* ctx, JSValueConst object)
{
  return static_cast<UrlWrapper*>(JS_GetOpaque2(ctx, object, g_url_class_id));
}

JSValue Read(JSContext* ctx, JSValueConst receiver, Part part)
{
  auto* wrapper = Unwrap(ctx, receiver);
  if (!wrapper)
    return JS_EXCEPTION;
  const auto value = AssociatedUrl(wrapper->params).GetComponent(part);
  return JS_NewStringLen(ctx, value.data(), value.size());
}

JSValue UrlComponentGetter(JSContext* ctx, JSValueConst receiver, int magic)
{
  return Read(ctx, receiver, kComponents[static_cast<std::size_t>(magic)].second);
}

JSValue UrlComponentSetter(JSContext* ctx, JSValueConst receiver, JSValueConst value, int magic)
{
  auto* wrapper = Unwrap(ctx, receiver);
  if (!wrapper)
    return JS_EXCEPTION;
  auto text = ToUsvString(ctx, value);
  if (!text)
    return JS_EXCEPTION;
  const auto part = kComponents[static_cast<std::size_t>(magic)].second;
  if (!AssociatedUrl(wrapper->params).SetComponent(part, *text)) {
    if (part == Part::kHref)
      return JS_ThrowTypeError(ctx, "invalid URL");
    return JS_UNDEFINED;
  }
  if (part == Part::kSearch || part == Part::kHref)
    ResetUrlQueryObject(wrapper->params);
  return JS_UNDEFINED;
}

JSValue SearchParams(JSContext* ctx, JSValueConst receiver)
{
  auto* wrapper = Unwrap(ctx, receiver);
  return wrapper ? JS_DupValue(ctx, wrapper->params) : JS_EXCEPTION;
}

JSValue ToString(JSContext* ctx, JSValueConst receiver, int, JSValueConst*)
{
  return Read(ctx, receiver, Part::kHref);
}

std::optional<url::Url> ParseInput(JSContext* ctx, int argc, JSValueConst* argv)
{
  if (argc == 0) {
    JS_ThrowTypeError(ctx, "URL requires an input");
    return std::nullopt;
  }
  auto input = ToUsvString(ctx, argv[0]);
  if (!input)
    return std::nullopt;
  std::optional<url::Url> base;
  // Even an absolute input cannot bypass validation of an explicit base.
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    auto text = ToUsvString(ctx, argv[1]);
    if (!text)
      return std::nullopt;
    auto parsed = url::Url::Parse(*text);
    if (!parsed)
      return std::nullopt;
    base.emplace(std::move(parsed).value());
  }
  auto parsed = base ? url::Url::Parse(*input, *base) : url::Url::Parse(*input);
  if (!parsed)
    return std::nullopt;
  parsed.value().NormalizeWebComponents();
  return std::move(parsed).value();
}

JSValue MakeUrl(JSContext* ctx, JSValueConst prototype, url::Url value)
{
  LocalValue params(ctx, MakeUrlQueryObject(ctx, std::move(value)));
  if (params.failed())
    return JS_EXCEPTION;
  JSValue object = JS_NewObjectProtoClass(ctx, prototype, g_url_class_id);
  if (!JS_IsException(object))
    JS_SetOpaque(object, new UrlWrapper{params.release()});
  return object;
}

JSValue Constructor(JSContext* ctx, JSValueConst target, int argc, JSValueConst* argv)
{
  auto value = ParseInput(ctx, argc, argv);
  if (!value)
    return JS_HasException(ctx) ? JS_EXCEPTION : JS_ThrowTypeError(ctx, "invalid URL");
  LocalValue proto(ctx, JS_GetPropertyStr(ctx, target, "prototype"));
  if (proto.failed())
    return JS_EXCEPTION;
  if (!JS_IsObject(proto.get())) {
    LocalValue fallback(ctx, JS_GetClassProto(ctx, g_url_class_id));
    return MakeUrl(ctx, fallback.get(), std::move(*value));
  }
  return MakeUrl(ctx, proto.get(), std::move(*value));
}

JSValue Parse(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
{
  auto value = ParseInput(ctx, argc, argv);
  if (!value)
    return JS_HasException(ctx) ? JS_EXCEPTION : JS_NULL;
  LocalValue proto(ctx, JS_GetClassProto(ctx, g_url_class_id));
  return MakeUrl(ctx, proto.get(), std::move(*value));
}

JSValue CanParse(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
{
  const bool valid = ParseInput(ctx, argc, argv).has_value();
  return JS_HasException(ctx) ? JS_EXCEPTION : JS_NewBool(ctx, valid);
}

} // namespace

void DefineHyperlinkAccessors(JSContext* ctx, JSValue prototype)
{
  for (const auto& [name, part] : kComponents) {
    if (part == Part::kHref)
      continue; // Reflected by the generated interface binding.
    const auto magic = static_cast<int>(part);
    DefineAccessor(ctx,
                   prototype,
                   name,
                   MakeGetterMagic(ctx, name, ElementGetAnchorUrlPart, magic),
                   part == Part::kOrigin
                       ? JS_UNDEFINED
                       : MakeSetterMagic(ctx, name, ElementSetAnchorUrlPart, magic));
  }
}

void DefineLocationAccessors(JSContext* ctx, JSValue location)
{
  for (const auto& [name, part] : kComponents) {
    if (part == Part::kHref || part == Part::kUsername || part == Part::kPassword)
      continue;
    const auto magic = static_cast<int>(part);
    DefineAccessor(ctx,
                   location,
                   name,
                   MakeGetterMagic(ctx, name, LocationPropGetter, magic),
                   part == Part::kOrigin ? JS_UNDEFINED
                                         : MakeSetterMagic(ctx, name, LocationPropSetter, magic));
  }
}

void InstallUrlGlobal(JSContext* ctx, JSValue global)
{
  JSRuntime* rt = JS_GetRuntime(ctx);
  {
    std::lock_guard lock(g_url_class_mutex);
    EnsureNativeClassId(rt, g_url_class_id);
    if (!JS_IsRegisteredClass(rt, g_url_class_id)) {
      JSClassDef definition{};
      definition.class_name = "URL";
      definition.finalizer = Finalize;
      definition.gc_mark = Mark;
      JS_NewClass(rt, g_url_class_id, &definition);
    }
  }
  JSValue prototype = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, prototype, "toString", JS_NewCFunction(ctx, ToString, "toString", 0));
  JS_SetPropertyStr(ctx, prototype, "toJSON", JS_NewCFunction(ctx, ToString, "toJSON", 0));
  for (std::size_t i = 0; i < kComponents.size(); ++i) {
    const int magic = static_cast<int>(i);
    const auto [name, part] = kComponents[i];
    DefineAccessor(ctx,
                   prototype,
                   name,
                   MakeGetterMagic(ctx, name, UrlComponentGetter, magic),
                   part == Part::kOrigin ? JS_UNDEFINED
                                         : MakeSetterMagic(ctx, name, UrlComponentSetter, magic));
  }
  DefineGetter(ctx, prototype, "searchParams", MakeGetter(ctx, "searchParams", SearchParams));
  JSValue constructor = JS_NewCFunction2(ctx, Constructor, "URL", 1, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, constructor, prototype);
  JS_SetPropertyStr(ctx, constructor, "parse", JS_NewCFunction(ctx, Parse, "parse", 1));
  JS_SetPropertyStr(ctx, constructor, "canParse", JS_NewCFunction(ctx, CanParse, "canParse", 1));
  JS_SetPropertyStr(ctx,
                    constructor,
                    "createObjectURL",
                    JS_NewCFunction(ctx, UrlCreateObjectUrl, "createObjectURL", 1));
  JS_SetPropertyStr(ctx,
                    constructor,
                    "revokeObjectURL",
                    JS_NewCFunction(ctx, UrlRevokeObjectUrl, "revokeObjectURL", 1));
  JS_SetPropertyStr(ctx, global, "URL", constructor);
  JS_SetClassProto(ctx, g_url_class_id, prototype);
}

} // namespace neko::javascript
