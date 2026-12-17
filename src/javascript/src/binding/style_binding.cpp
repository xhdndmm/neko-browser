// Live CSS declarations. An inline view is cached for its element's lifetime.
// Computed views are distinct and read-only. Both borrow the element from the
// binder, which retains detached nodes and owns the page's script context.
#include "neko/css/parser.h"
#include "neko/dom/element.h"

#include "binding_internal.h"
#include "iterable.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <quickjs.h>
#include <string>
#include <string_view>
#include <unordered_map>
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

std::vector<css::Declaration> NormalizedDeclarations(std::string_view text)
{
  auto parsed = css::ParseDeclarationBlock(text);
  std::unordered_map<std::string, std::size_t> positions;
  std::vector<css::Declaration> out;
  for (auto& decl : parsed) {
    if (decl.value.empty() && !decl.property.starts_with("--"))
      continue;
    const auto [it, inserted] = positions.emplace(decl.property, out.size());
    if (inserted)
      out.push_back(std::move(decl));
    else if (decl.important || !out[it->second].important)
      out[it->second] = std::move(decl);
  }
  return out;
}

struct Declaration
{
  Declaration(Impl& owner, dom::Element& target, bool computed_style, bool pseudo)
      : impl(owner), element(target), computed(computed_style), unsupported_pseudo(pseudo)
  {}
  Impl& impl;
  dom::Element& element;
  bool computed;
  bool unsupported_pseudo;
  std::optional<std::uint64_t> version;
  std::map<std::string, std::string> values;
  std::string inline_text;
  std::vector<css::Declaration> declarations;
  std::vector<std::string> names;

  const auto& InlineValues()
  {
    const auto raw = element.GetAttribute("style").value_or("");
    if (raw != inline_text) {
      inline_text = raw;
      declarations = NormalizedDeclarations(inline_text);
      names.clear();
      for (const auto& decl : declarations)
        names.push_back(decl.property);
    }
    return declarations;
  }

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
      names.clear();
      for (const auto& [name, _] : values)
        names.push_back(name);
    }
    return values;
  }
  const auto& Names()
  {
    if (computed)
      ComputedValues();
    else
      InlineValues();
    return names;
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
    JS_SetOpaque(object, new Declaration(impl, element, computed, pseudo));
  return object;
}

std::string PropertyName(std::string name)
{
  return name.starts_with("--") ? name : ToLower(name);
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
    for (const auto& d : style.InlineValues())
      if (d.property == name)
        return JS_NewStringLen(ctx, d.value.data(), d.value.size());
  }
  return JS_NewString(ctx, "");
}

JSValue ReadOnly(JSContext* ctx)
{
  return ThrowDomException(ctx, "NoModificationAllowedError", "computed styles are read-only");
}

std::optional<std::string> StyleString(JSContext* ctx, JSValueConst value)
{
  if (JS_IsNull(value))
    return std::string();
  return ToUsvString(ctx, value);
}

JSValue StyleGetCssText(JSContext* ctx, JSValueConst self)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  std::string text = style->computed ? std::string() : SerializeInlineStyle(style->InlineValues());
  if (!text.empty())
    text.push_back(';');
  return JS_NewStringLen(ctx, text.data(), text.size());
}

JSValue StyleSetCssText(JSContext* ctx, JSValueConst self, JSValueConst value)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  auto text = StyleString(ctx, value);
  if (!text)
    return JS_EXCEPTION;
  if (style->computed)
    return ReadOnly(ctx);
  const auto serialized = SerializeInlineStyle(NormalizedDeclarations(*text));
  style->impl.SetReflectedAttribute(style->element, "style", serialized);
  return JS_UNDEFINED;
}

JSValue StyleGetLength(JSContext* ctx, JSValueConst self)
{
  auto* style = StyleOf(ctx, self);
  return style ? JS_NewInt64(ctx, static_cast<int64_t>(style->Names().size())) : JS_EXCEPTION;
}

JSValue StyleItem(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  if (argc < 1)
    return JS_ThrowTypeError(ctx, "item requires an index");
  uint32_t index = 0;
  if (JS_ToUint32(ctx, &index, argv[0]) < 0)
    return JS_EXCEPTION;
  const auto& names = style->Names();
  return index < names.size() ? JS_NewStringLen(ctx, names[index].data(), names[index].size())
                              : JS_NewString(ctx, "");
}

JSValue StyleGetPropertyPriority(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv)
{
  auto* style = StyleOf(ctx, self);
  if (!style)
    return JS_EXCEPTION;
  if (argc < 1)
    return JS_ThrowTypeError(ctx, "getPropertyPriority requires a property");
  const auto text = ToUsvString(ctx, argv[0]);
  if (!text)
    return JS_EXCEPTION;
  if (!style->computed) {
    const auto name = PropertyName(*text);
    for (const auto& decl : style->InlineValues())
      if (decl.property == name && decl.important)
        return JS_NewString(ctx, "important");
  }
  return JS_NewString(ctx, "");
}

JSValue WriteProperty(JSContext* ctx,
                      Declaration& style,
                      const std::string& name,
                      const std::string& value,
                      bool remove,
                      std::string_view priority = {})
{
  if (style.computed)
    return ReadOnly(ctx);
  auto decls = style.InlineValues();
  auto it =
      std::find_if(decls.begin(), decls.end(), [&](const auto& d) { return d.property == name; });
  std::string removed;
  // CSSOM removes the declaration on an empty value even for invalid priority.
  if (value.empty()) {
    if (it == decls.end())
      return remove ? JS_NewString(ctx, "") : JS_UNDEFINED;
    removed = std::move(it->value);
    decls.erase(it);
  } else {
    if (!priority.empty() && priority != "important")
      return JS_UNDEFINED;
    auto next = css::ParseSingleProperty(name, value);
    if (!next)
      return JS_UNDEFINED;
    next->important = !priority.empty();
    if (it != decls.end()) {
      if (it->value == next->value && it->important == next->important)
        return JS_UNDEFINED;
      *it = std::move(*next);
    } else {
      decls.push_back(std::move(*next));
    }
  }
  const auto text = SerializeInlineStyle(decls);
  style.impl.SetReflectedAttribute(style.element, "style", text);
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
  auto value = StyleString(ctx, argv[1]);
  if (!value)
    return JS_EXCEPTION;
  std::string priority;
  if (argc > 2 && !JS_IsUndefined(argv[2])) {
    auto text = StyleString(ctx, argv[2]);
    if (!text)
      return JS_EXCEPTION;
    priority = ToLower(*text);
  }
  return WriteProperty(ctx, *style, PropertyName(*name), *value, false, priority);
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
  auto text = StyleString(ctx, value);
  if (!text)
    return JS_EXCEPTION;
  return WriteProperty(
      ctx, *style, std::string(kStyleProps[static_cast<std::size_t>(magic)]), *text, false);
}

// Web IDL indexed getters expose live property names. Numeric keys outside
// the list are absent, whereas item() returns an empty string for them.
int GetIndex(JSContext* ctx, JSPropertyDescriptor* desc, JSValueConst self, JSAtom atom)
{
  size_t length = 0;
  const char* key = JS_AtomToCStringLen(ctx, &length, atom);
  if (!key)
    return -1;
  uint32_t index = 0;
  const auto result = std::from_chars(key, key + length, index);
  const bool valid =
      result.ec == std::errc{} && result.ptr == key + length && (length == 1 || *key != '0');
  JS_FreeCString(ctx, key);
  if (!valid)
    return 0;
  auto* style = static_cast<Declaration*>(JS_GetOpaque(self, g_style_class_id));
  if (!style)
    return 0;
  const auto& names = style->Names();
  if (index >= names.size())
    return 0;
  if (desc) {
    desc->flags = JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE;
    desc->value = JS_NewStringLen(ctx, names[index].data(), names[index].size());
    desc->getter = desc->setter = JS_UNDEFINED;
    if (JS_IsException(desc->value))
      return -1;
  }
  return 1;
}

int ListIndices(JSContext* ctx, JSPropertyEnum** table, uint32_t* length, JSValueConst self)
{
  *table = nullptr;
  *length = 0;
  auto* style = static_cast<Declaration*>(JS_GetOpaque(self, g_style_class_id));
  if (!style)
    return 0;
  const auto count = style->Names().size();
  if (count == 0)
    return 0;
  auto* keys = static_cast<JSPropertyEnum*>(js_malloc(ctx, count * sizeof(JSPropertyEnum)));
  if (!keys)
    return -1;
  for (uint32_t i = 0; i < count; ++i) {
    keys[i].atom = JS_NewAtomUInt32(ctx, i);
    keys[i].is_enumerable = true;
  }
  *table = keys;
  *length = static_cast<uint32_t>(count);
  return 0;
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

JSValue ElementSetStyle(JSContext* ctx, JSValueConst self, JSValueConst value)
{
  LocalValue style(ctx, ElementGetStyle(ctx, self));
  return style.failed() ? JS_EXCEPTION : StyleSetCssText(ctx, style.get(), value);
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
      static JSClassExoticMethods indexed = [] {
        JSClassExoticMethods methods{};
        methods.get_own_property = GetIndex;
        methods.get_own_property_names = ListIndices;
        return methods;
      }();
      definition.exotic = &indexed;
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
