// Live CSS declarations. An inline view is cached for its element's lifetime.
// Computed views are distinct and read-only. Both borrow the element from the
// binder, which retains detached nodes and owns the page's script context.
#include "neko/css/parser.h"
#include "neko/dom/element.h"

#include "binding_internal.h"
#include "iterable.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <quickjs.h>
#include <string>
#include <string_view>
#include <vector>

namespace neko::javascript {
namespace {

// Only expose direct property names understood by the style engine.
constexpr std::string_view kStyleProps[] = {
    "width",
    "height",
    "min-width",
    "min-height",
    "max-width",
    "max-height",
    "color",
    "background-color",
    "font-size",
    "font-family",
    "font-weight",
    "font-style",
    "line-height",
    "text-align",
    "display",
    "position",
    "float",
    "margin-top",
    "margin-right",
    "margin-bottom",
    "margin-left",
    "padding-top",
    "padding-right",
    "padding-bottom",
    "padding-left",
    "zoom",
    "margin",
    "padding",
    "background",
    "border",
    "border-color",
    "border-width",
    "border-style",
    "border-top-width",
    "border-bottom-width",
    "border-left-width",
    "border-right-width",
    "font",
    "inset",
    "gap",
    "overflow",
    "white-space",
    "flex-direction",
    "flex-wrap",
    "flex-grow",
    "flex-shrink",
    "order",
    "opacity",
    "visibility",
    "box-sizing",
    "top",
    "left",
    "bottom",
    "right",
    "z-index",
    "pointer-events",
    "text-decoration",
    "background-image",
    "justify-content",
    "align-items",
    "align-self",
    "flex",
    "flex-basis",
    "grid-template-columns",
    "grid-template-rows",
    "row-gap",
    "column-gap",
    "border-radius",
    "box-shadow",
    "object-fit",
};

JSClassID g_style_class_id = 0;
std::mutex g_style_class_mutex;

struct Declaration
{
  Impl& impl;
  dom::Element& element;
  bool computed;
  bool unsupported_pseudo;
  std::optional<std::uint64_t> version;
  std::map<std::string, std::string> values;

  const auto& ComputedValues()
  {
    if (unsupported_pseudo || !impl.apis.computed_style)
      return values;
    impl.EnsureLayoutForRead();
    std::optional<std::uint64_t> current;
    if (impl.apis.layout_version)
      current = impl.apis.layout_version();
    if (!current || current != version) {
      values = impl.apis.computed_style(&element);
      version = current;
    }
    return values;
  }
};

void Finalize(JSRuntime*, JSValue style)
{
  delete static_cast<Declaration*>(JS_GetOpaque(style, g_style_class_id));
}

Declaration* StyleOf(JSContext* ctx, JSValueConst self)
{
  LocalValue receiver(ctx, ResolveProxyReceiver(ctx, self));
  return static_cast<Declaration*>(JS_GetOpaque2(ctx, receiver.get(), g_style_class_id));
}

JSValue NewStyle(Impl& impl, dom::Element& element, bool computed, bool pseudo = false)
{
  JSValue object = JS_NewObjectProtoClass(impl.ctx, impl.style_proto, g_style_class_id);
  if (!JS_IsException(object))
    JS_SetOpaque(object, new Declaration{impl, element, computed, pseudo, {}, {}});
  return object;
}

std::string PropertyName(std::string name)
{
  return name.starts_with("--") ? name : ToLower(name);
}

auto InlineValues(const dom::Element& element)
{
  return css::ParseDeclarationBlock(element.GetAttribute("style").value_or(""));
}

std::string SerializeInlineStyle(const std::vector<css::Declaration>& decls)
{
  std::string out;
  for (const auto& d : decls) {
    if (!out.empty())
      out += "; ";
    out += d.property + ": " + d.value;
    if (d.important)
      out += " !important";
  }
  return out;
}

JSValue ReadProperty(JSContext* ctx, Declaration& style, const std::string& name)
{
  if (style.computed) {
    const auto& values = style.ComputedValues();
    if (const auto it = values.find(name); it != values.end())
      return JS_NewStringLen(ctx, it->second.data(), it->second.size());
  } else {
    for (const auto& d : InlineValues(style.element))
      if (d.property == name)
        return JS_NewStringLen(ctx, d.value.data(), d.value.size());
  }
  return JS_NewString(ctx, "");
}

JSValue WriteProperty(JSContext* ctx,
                      Declaration& style,
                      const std::string& name,
                      const std::string& value,
                      bool remove)
{
  if (style.computed)
    return ThrowDomException(ctx, "NoModificationAllowedError", "computed styles are read-only");
  auto decls = InlineValues(style.element);
  std::string removed;
  std::erase_if(decls, [&](const auto& d) {
    if (d.property != name)
      return false;
    removed = d.value;
    return true;
  });
  if (!value.empty())
    decls.push_back(css::Declaration{name, value, false});
  const auto text = SerializeInlineStyle(decls);
  style.impl.SetReflectedAttribute(
      style.element, "style", text.empty() ? std::nullopt : std::optional<std::string_view>(text));
  return remove ? JS_NewStringLen(ctx, removed.data(), removed.size()) : JS_UNDEFINED;
}

JSValue StyleSetProperty(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  if (argc < 2)
    return JS_ThrowTypeError(ctx, "setProperty requires (property, value)");
  auto name = ToUsvString(ctx, argv[0]);
  if (!name)
    return JS_EXCEPTION;
  auto value = ToUsvString(ctx, argv[1]);
  if (!value)
    return JS_EXCEPTION;
  return WriteProperty(ctx, *style, PropertyName(*name), *value, false);
}

JSValue StyleGetPropertyValue(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  if (argc < 1)
    return JS_ThrowTypeError(ctx, "getPropertyValue requires a property");
  auto name = ToUsvString(ctx, argv[0]);
  return name ? ReadProperty(ctx, *style, PropertyName(*name)) : JS_EXCEPTION;
}

JSValue StyleRemoveProperty(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  if (argc < 1)
    return JS_ThrowTypeError(ctx, "removeProperty requires a property");
  auto name = ToUsvString(ctx, argv[0]);
  return name ? WriteProperty(ctx, *style, PropertyName(*name), "", true) : JS_EXCEPTION;
}

JSValue StyleGetProperty(JSContext* ctx, JSValueConst self, int magic)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  return ReadProperty(ctx, *style, std::string(kStyleProps[static_cast<std::size_t>(magic)]));
}

JSValue StyleSetPropertyDirect(JSContext* ctx, JSValueConst self, JSValueConst value, int magic)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  auto text = ToUsvString(ctx, value);
  if (!text)
    return JS_EXCEPTION;
  return WriteProperty(
      ctx, *style, std::string(kStyleProps[static_cast<std::size_t>(magic)]), *text, false);
}

} // namespace

JSValue ElementGetStyle(JSContext* ctx, JSValueConst self)
{
  auto* impl = ImplFor(ctx, self);
  auto* element = AsElement(UnwrapNodeArgument(ctx, self));
  if (!impl || !element)
    return JS_ThrowTypeError(ctx, "not an element");
  if (const auto it = impl->inline_styles.find(element); it != impl->inline_styles.end())
    return JS_DupValue(ctx, it->second);
  JSValue style = NewStyle(*impl, *element, false);
  if (!JS_IsException(style))
    impl->inline_styles.emplace(element, JS_DupValue(ctx, style));
  return style;
}

JSValue WindowGetComputedStyle(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* impl = ImplFor(ctx, self);
  auto* element = argc >= 1 ? AsElement(UnwrapNodeArgument(ctx, argv[0])) : nullptr;
  if (!impl || !element)
    return JS_ThrowTypeError(ctx, "getComputedStyle requires an element");
  bool pseudo = false;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
    const auto name = ToUsvString(ctx, argv[1]);
    if (!name)
      return JS_EXCEPTION;
    pseudo = !name->empty();
  }
  return NewStyle(*impl, *element, true, pseudo);
}

#include "generated/style_binding_generated.inc"

void DefineStylePrototype(JSContext* ctx, Impl& impl)
{
  JSRuntime* rt = JS_GetRuntime(ctx);
  {
    std::lock_guard lock(g_style_class_mutex);
    EnsureNativeClassId(rt, g_style_class_id);
    if (!JS_IsRegisteredClass(rt, g_style_class_id)) {
      JSClassDef definition{};
      definition.class_name = "CSSStyleDeclaration";
      definition.finalizer = Finalize;
      JS_NewClass(rt, g_style_class_id, &definition);
    }
  }
  for (std::size_t i = 0; i < std::size(kStyleProps); ++i) {
    const std::string prop(kStyleProps[i]);
    std::string camel;
    bool upper = false;
    for (char c : prop) {
      if (c == '-') {
        upper = true;
        continue;
      }
      camel.push_back(upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c);
      upper = false;
    }
    const auto define = [&](const char* name) {
      const auto magic = static_cast<int>(i);
      DefineAccessor(ctx,
                     impl.style_proto,
                     name,
                     MakeGetterMagic(ctx, name, StyleGetProperty, magic),
                     MakeSetterMagic(ctx, name, StyleSetPropertyDirect, magic));
    };
    define(camel.c_str());
    if (prop != camel)
      define(prop.c_str());
    if (prop == "float")
      define("cssFloat");
  }
  DefineGeneratedStyleBindingStyleProto(ctx, impl);
}

} // namespace neko::javascript
