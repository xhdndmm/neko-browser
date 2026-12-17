// Internal header shared by the dom_binding implementation files.
//
// dom_binding.cpp used to be a single 8600-line translation unit; it is now
// split by API family (node/element/document/style/event/storage/global/ui
// bindings) around this header.  Everything here is private to the
// neko::javascript module: the header lives in src/ and is never installed.
//
// Threading: thread-confined, like ScriptEngine.  Use a binder from one
// thread at a time.

#pragma once

#include "neko/javascript/dom_binding.h"

#include "native_class_id.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <quickjs.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace neko::javascript {

// ---------------------------------------------------------------------------
// Process-wide QuickJS plumbing.
//
// Every DomBinder creates its own runtime, but the wrapper class ids and the
// ctx -> Impl registry are shared across runtimes.  Each class id is assigned
// once (JS_NewClassID is idempotent for a non-zero output) and the class is
// registered once per runtime (see Ensure*ClassRegistered below).
// ---------------------------------------------------------------------------

extern JSClassID g_node_class_id;
extern std::mutex g_class_mutex;
extern std::unordered_set<JSRuntime*> g_class_registered;

// Opaque data attached to every node wrapper (also reused for style objects,
// whose opaque carries the owning element).
struct NodeWrapper
{
  Impl* impl = nullptr;
  dom::Node* node = nullptr; // null when detached
  bool is_node = false;      // ancillary objects (style, classList) also carry their element
};

// Registers the "Node" wrapper class on |rt| when not yet registered.
void EnsureNodeClassRegistered(JSRuntime* rt);

struct AttrWrapper
{
  Impl* impl = nullptr;
  dom::Element* element = nullptr;
  std::string name;
};

extern JSClassID g_attr_class_id;
extern std::mutex g_attr_class_mutex;
extern std::unordered_set<JSRuntime*> g_attr_class_registered;
void EnsureAttrClassRegistered(JSRuntime* rt);

// Opaque state attached to every Range object: the owning binder plus the two
// boundary points (start/end node + offset).  Offsets are in the DOM "node
// length" (UTF-16 code units for character data, child count otherwise).
//
// This is a static snapshot range: the DOM has no document back-pointer or
// mutation hook, so the live-range adjustment algorithms of DOM §5.5 are NOT
// IMPLEMENTED (see range_binding.cpp).  Nodes are kept alive for the binder's
// lifetime, so a stored node pointer never dangles.
struct RangeWrapper
{
  Impl* impl = nullptr;
  // The document this range belongs to (document.createRange() uses the
  // receiver document; new Range() uses the current global's document).
  dom::Document* document = nullptr;
  dom::Node* start = nullptr;
  std::size_t start_offset = 0;
  dom::Node* end = nullptr;
  std::size_t end_offset = 0;
};

extern JSClassID g_range_class_id;
void EnsureRangeClassRegistered(JSRuntime* rt);
RangeWrapper* UnwrapRange(JSValueConst value);

// Opaque state attached to every Event object (new Event(...) or the fresh
// event created by a dispatch).  target/currentTarget are owned JSValues
// (Dup'd node wrappers) stored here rather than as JS properties: the
// prototype's target/currentTarget getters must not read the same-named
// property (that would recurse), and storing them on the wrapper keeps the
// dispatch state in one place.
struct EventWrapper
{
  EventWrapper(Impl* i, std::string t, bool b, bool c)
      : impl(i), type(std::move(t)), bubbles(b), cancelable(c)
  {}
  Impl* impl = nullptr;
  std::string type;
  bool bubbles = false;
  bool cancelable = false;
  bool default_prevented = false;
  bool propagation_stopped = false;
  bool immediate_stopped = false;
  // Legacy initEvent() must throw InvalidStateError once the event has been
  // dispatched (DOM Standard §2.9 "Legacy event initializers").
  bool dispatched = false;
  int event_phase = 0; // 0 none, 1 capture, 2 target, 3 bubble
  // KeyboardEvent fields (empty for non-keyboard events).
  std::string key;
  std::string code;
  int key_code = 0; // legacy UI Events keyCode
  // Pointer/MouseEvent fields.
  double client_x = 0;
  double client_y = 0;
  int button = 0;
  // WheelEvent vertical scroll delta (px).
  double delta_y = 0;
  JSValue target = JS_UNDEFINED;         // owned node wrapper (or undefined)
  JSValue current_target = JS_UNDEFINED; // owned node wrapper (or undefined)
};

extern JSClassID g_event_class_id;
extern std::mutex g_event_class_mutex;
extern std::unordered_set<JSRuntime*> g_event_class_registered;

// Dataset registry lives in element_binding.cpp; the destructor (impl.cpp)
// erases runtimes from it.
extern std::mutex g_dataset_class_mutex;
extern std::unordered_set<JSRuntime*> g_dataset_class_registered;

// Registers the "Event" wrapper class on |rt| when not yet registered.
void EnsureEventClassRegistered(JSRuntime* rt);

// Registers the "DOMStringMap" (element.dataset) exotic class on |rt| when
// not yet registered.
void EnsureDatasetClassRegistered(JSRuntime* rt);

extern std::mutex g_ctx_mutex;
extern std::unordered_map<JSContext*, Impl*> g_ctx_to_impl;

// ---------------------------------------------------------------------------
// Shared helpers (defined in impl.cpp unless noted otherwise).
// ---------------------------------------------------------------------------

// Web IDL receiver unwrapping.  A Proxy whose target is a platform object
// acts as that object for interface members, and accessors invoked through
// the proxy receive it as |this|.  Page frameworks exploit this: Vue's
// reactivity calls Reflect.get(target, key, receiver) with a Proxy receiver
// (bilibili's bundle reads parentElement / querySelectorAll that way), and
// Chrome/Firefox resolve the receiver to the target node.  Unwraps nested
// proxies fully and returns a new reference the caller must free; revoked or
// failing proxies fall back to a dup of |val| (the caller then reports the
// usual invalid-receiver TypeError).
JSValue ResolveProxyReceiver(JSContext* ctx, JSValueConst val);

// Resolves the owning Impl for a C callback.  Prefers the opaque wrapper on
// |this_val| (node methods, resolved through proxies), then falls back to the
// ctx registry (global functions like setTimeout, whose this_val is the
// global object).
Impl* ImplFor(JSContext* ctx, JSValueConst this_val);

dom::Node* UnwrapNode(JSContext* ctx, JSValueConst this_val);
dom::Node* UnwrapNodeArgument(JSContext* ctx, JSValueConst value);
dom::Element* AsElement(dom::Node* node);
int32_t NodeTypeNumber(dom::NodeType type);

EventWrapper* UnwrapEvent(JSValueConst value);
// Reads the 'type' of an event-like value: the opaque wrapper's type for a
// real Event, else the JS 'type' property (for plain {type: ...} objects,
// which dispatchEvent still accepts as a shortcut).
bool EventTypeOf(JSContext* ctx, JSValueConst value, std::string* out);
// True when |value| is a real Event object.
bool IsEvent(JSValueConst value);

std::string NodeNameOf(const dom::Node& node);

// Converts an argument to a string (JS ToString semantics).  On conversion
// failure a pending exception is cleared and false is returned.
std::string ArgString(JSContext* ctx, JSValueConst value, bool* ok);
// Web IDL USVString. Replace unmatched UTF-16 surrogates, preserve NULs,
// and leave any exception from JS string conversion pending.
std::optional<std::string> ToUsvString(JSContext* ctx, JSValueConst value);

std::string ToLower(std::string s);
std::string ToUpper(std::string s);

bool IsAncestorOf(const dom::Node* ancestor, const dom::Node* node);

// Deep or shallow clone of a node (cloneNode).  Documents cannot be cloned.
std::unique_ptr<dom::Node> CloneNodeImpl(const dom::Node& source, bool deep);

void LogErrorToConsole(JSContext* ctx, JSValueConst text);

// Throws a DOMException with the given WebIDL exception name (DOM spec §4.4,
// WebIDL §3.5).  DOM tree operations report NotFoundError, HierarchyRequestError,
// InvalidNodeTypeError, etc. rather than a plain TypeError.
JSValue ThrowDomException(JSContext* ctx, std::string_view name, std::string_view message);

// Web IDL EventListener handling shared by every DOM event target: a listener
// is either a function or an object with a callable handleEvent, and a
// null/undefined listener means "none" (addEventListener is a no-op).
bool IsEventListener(JSContext* ctx, JSValueConst value);
bool IsNullishListener(JSValueConst value);
JSValue CallEventListener(
    JSContext* ctx, JSValueConst listener, JSValueConst this_val, int argc, JSValueConst* argv);

// CORS (Fetch §4.1): a cross-origin response may only be exposed when it
// grants access via Access-Control-Allow-Origin ("*" or the page's own
// origin).  Same-origin responses pass unconditionally.  Returns an error
// (a network error in fetch terms) when the response may not be read.
// Preflight (§4.2) and Access-Control-Expose-Headers filtering are NOT
// IMPLEMENTED -- documented in the compatibility matrix.
// Fetch §2.2.3: the Origin header rides on cross-origin requests (POSTs and
// cross-origin alike).  Returns the request headers a call to |request_url|
// from page |page_url| must send -- currently just the Origin header, and
// empty for same-origin requests.
std::vector<std::pair<std::string, std::string>> CorsRequestHeaders(const std::string& page_url,
                                                                    const std::string& request_url);

base::Result<void> CheckCorsAccess(const std::string& page_url,
                                   const std::string& request_url,
                                   const FetchResponse& response);

// ---------------------------------------------------------------------------
// Inline style attribute helpers (backing CSSStyleDeclaration); defined in
// style_binding.cpp.
// ---------------------------------------------------------------------------

struct InlineDecl
{
  std::string property; // lowercased
  std::string value;    // trimmed, without !important
  bool important = false;
};

std::vector<InlineDecl> ParseInlineStyle(std::string_view attr);
std::string SerializeInlineStyle(const std::vector<InlineDecl>& decls);
std::string CurrentStyleAttr(const dom::Element& element);
void SetStyleAttr(dom::Element& element, const std::string& value);

// The CSS property names reachable through the direct style accessors.  The
// magic value of a getter/setter indexes this table.
// The properties Element.style mirrors as direct camelCase accessors.  Shorthand
// names are included on purpose: the binding only has to write the declaration
// into the inline style attribute, and the CSS engine's declaration parser is
// what expands `margin: 4px 8px` or `background: #f00` (the same parser that
// handles a stylesheet).  Before this they were silently ignored -- `style.
// background = '#ff0000'` in a click handler changed nothing, which is invisible
// to the page and to the developer.
inline constexpr std::array<std::string_view, 28> kStyleProps = {
    "width",
    "height",
    "color",
    "background-color",
    "font-size",
    "font-family",
    "line-height",
    "text-align",
    "display",
    "margin-top",
    "margin-right",
    "margin-bottom",
    "margin-left",
    "padding-top",
    "padding-right",
    "padding-bottom",
    "padding-left",
    "zoom",
    // Shorthands (expanded by the cascade, not here).
    "margin",
    "padding",
    "background",
    "border",
    "border-color",
    "border-width",
    "border-style",
    "font",
    "inset",
    "gap",
};

// ---------------------------------------------------------------------------
// Accessor/method registration helpers.
//
// QuickJS's C API stores every native callback as a JSCFunction* and selects
// the actual calling convention through the cproto argument.  Casting the
// (differently-typed) getter/setter/magic functions to JSCFunction* is the
// documented extension pattern; the cast-function-type warning is suppressed
// locally because the conversion is required by the QuickJS API.
// ---------------------------------------------------------------------------

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type"
#endif

inline void
DefineAccessor(JSContext* ctx, JSValue proto, const char* name, JSValue getter, JSValue setter)
{
  JSAtom atom = JS_NewAtom(ctx, name);
  JS_DefinePropertyGetSet(ctx, proto, atom, getter, setter, JS_PROP_C_W_E);
  JS_FreeAtom(ctx, atom);
}

template <typename Fn> JSValue MakeGetter(JSContext* ctx, const char* name, Fn fn)
{
  return JS_NewCFunction2(ctx, reinterpret_cast<JSCFunction*>(fn), name, 0, JS_CFUNC_getter, 0);
}

template <typename Fn> JSValue MakeSetter(JSContext* ctx, const char* name, Fn fn)
{
  return JS_NewCFunction2(ctx, reinterpret_cast<JSCFunction*>(fn), name, 0, JS_CFUNC_setter, 0);
}

template <typename Fn> JSValue MakeGetterMagic(JSContext* ctx, const char* name, Fn fn, int magic)
{
  return JS_NewCFunction2(
      ctx, reinterpret_cast<JSCFunction*>(fn), name, 0, JS_CFUNC_getter_magic, magic);
}

template <typename Fn> JSValue MakeSetterMagic(JSContext* ctx, const char* name, Fn fn, int magic)
{
  return JS_NewCFunction2(
      ctx, reinterpret_cast<JSCFunction*>(fn), name, 0, JS_CFUNC_setter_magic, magic);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

inline void DefineGetter(JSContext* ctx, JSValue proto, const char* name, JSValue getter)
{
  DefineAccessor(ctx, proto, name, getter, JS_UNDEFINED);
}

// DOM eventPhase values (DOM Standard §2.9).
inline constexpr int kEventNone = 0;
inline constexpr int kEventCapturing = 1;
inline constexpr int kEventAtTarget = 2;
inline constexpr int kEventBubbling = 3;

// ---------------------------------------------------------------------------
// Prototype/interface construction (implemented across the binding files).
// ---------------------------------------------------------------------------

void DefineNodePrototype(JSContext* ctx, Impl& impl);       // node_binding.cpp
void DefineElementPrototype(JSContext* ctx, Impl& impl);    // element_binding.cpp
void DefineDocumentPrototype(JSContext* ctx, Impl& impl);   // document_binding.cpp
void DefineStylePrototype(JSContext* ctx, Impl& impl);      // style_binding.cpp
void DefineStyleSheetPrototype(JSContext* ctx, Impl& impl); // document_binding.cpp
void DefineEventPrototype(JSContext* ctx, Impl& impl);      // event_binding.cpp
void DefineClassListPrototype(JSContext* ctx, Impl& impl);  // element_binding.cpp
// Element-level global event handler attributes (onclick/oninput/...),
// defined in event_binding.cpp and called from DefineElementPrototype.
void DefineElementEventHandlers(JSContext* ctx, Impl& impl);

// Web IDL-style interface constructor support (impl.cpp): exposes each DOM
// interface name as a global constructor whose .prototype is the live
// prototype ("Illegal constructor" when constructed directly).
JSValue IllegalConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);
void DefineInterface(
    JSContext* ctx, JSValue global, const char* name, JSValue proto, bool set_constructor = true);
JSValue
MessageEventConstructor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue SecurityPolicyViolationEventConstructor(JSContext* ctx,
                                                JSValueConst this_val,
                                                int argc,
                                                JSValueConst* argv);

// ---------------------------------------------------------------------------
// Native callbacks referenced directly by Impl's constructor / methods.
// Definitions live in the binding file that owns the API family.
// ---------------------------------------------------------------------------

// node_binding.cpp
JSValue CharacterDataGetData(JSContext* ctx, JSValueConst this_val);
JSValue DocumentTypeGetName(JSContext* ctx, JSValueConst this_val);
JSValue DocumentTypeGetPublicId(JSContext* ctx, JSValueConst this_val);
JSValue DocumentTypeGetSystemId(JSContext* ctx, JSValueConst this_val);
JSValue CharacterDataSetData(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue NodeListItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue NodeListLength(JSContext* ctx, JSValueConst this_val);
JSValue
HTMLCollectionNamedItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
// Referenced from other binding files (innerText getter, window listener
// forwarding, insertAdjacentHTML reference-node resolution).
JSValue NodeGetTextContent(JSContext* ctx, JSValueConst this_val);
JSValue NodeAddEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
NodeRemoveEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue NodeDispatchEvent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
dom::Node* SiblingOf(dom::Node* node, int offset);

enum class InsertionMethod
{
  kAppend,
  kPrepend,
  kReplaceChildren,
  kBefore,
  kAfter,
  kReplaceWith
};
JSValue InsertVariadic(
    JSContext* ctx, JSValueConst receiver, int argc, JSValueConst* argv, InsertionMethod method);
// Range must validate before splitting a text node.
bool CheckPreInsertion(JSContext* ctx, dom::Node* parent, dom::Node* node, dom::Node* reference);
// Parser-created fragments and text have no JS wrapper. Scripts parsed by
// innerHTML / insertAdjacentHTML stay inert even if a later move connects them.
JSValue InsertFreshContent(Impl& impl,
                           dom::Node* parent,
                           std::unique_ptr<dom::Node> node,
                           dom::Node* reference,
                           bool replace_all);

// Shared insertion core (node_insertion.cpp) for appendChild/insertBefore and the
// modern insertion methods (prepend/before/after/replaceWith) plus
// Element.insertAdjacentElement: validates the insertion, adopts |child|
// (removing it from its previous parent), inserts it before |reference|
// (nullptr appends) and marks the DOM dirty.  Returns the wrapped |child|, or an
// exception value when the insertion is invalid.
JSValue InsertNodeChecked(JSContext* ctx,
                          Impl* impl,
                          dom::Node* parent,
                          dom::Node* child,
                          dom::Node* reference,
                          const char* operation,
                          dom::Node* replaced = nullptr);

// event_binding.cpp — maps an event type to its global handler property name
// ("click" -> "onclick"); used by Impl::FireEventHandler (impl.cpp).
const char* OnHandlerForType(std::string_view type);

// document_binding.cpp — first matching element by tag (used by
// DocGetHead/DocGetTitle and the element file's head/title helpers).
dom::Element* FindElementByTag(const dom::Node& root, std::string_view tag);
JSValue DocCreateTreeWalker(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue TreeWalkerNextNode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// range_binding.cpp — the Range interface (DOM §5.5).  MakeRangeObject creates
// a Range with the given boundary points; |prototype| may be JS_UNDEFINED to
// use the document's Range.prototype (document.createRange()).
JSValue MakeRangeObject(JSContext* ctx,
                        Impl& impl,
                        dom::Document* document,
                        dom::Node* start,
                        std::size_t start_offset,
                        dom::Node* end,
                        std::size_t end_offset,
                        JSValueConst prototype);
void DefineRangePrototype(JSContext* ctx, Impl& impl);

// Boundary-point helpers from range_binding.cpp, reused by the Selection
// binding (selection_binding.cpp) so the DOM §5.5 rules have one
// implementation instead of a second, subtly different copy:
//   * RangeRootNode       — the root of |node|'s tree (nullptr for nullptr).
//   * RangeNodeLength     — DOM "node length": UTF-16 code units for
//                           character data, the child count otherwise, 0 for a
//                           doctype.
//   * CompareRangeBoundaryPoints — -1/0/1 in tree order; both points must be
//                           in the same tree (callers check the roots).
//   * StringifyRangeBoundaries — the Range stringifier for an arbitrary
//                           boundary pair ("" when collapsed or cross-tree).
//   * DeleteRangeContentsBetween — runs Range.deleteContents() on the pair
//                           (offsets clamped, points ordered) and reports the
//                           collapsed point, so Selection.deleteFromDocument()
//                           mutates the DOM exactly like Range does.
dom::Node* RangeRootNode(dom::Node* node);
std::size_t RangeNodeLength(const dom::Node& node);
int CompareRangeBoundaryPoints(const dom::Node* a,
                               std::size_t a_offset,
                               const dom::Node* b,
                               std::size_t b_offset);
std::string StringifyRangeBoundaries(dom::Node* start,
                                     std::size_t start_offset,
                                     dom::Node* end,
                                     std::size_t end_offset);
bool DeleteRangeContentsBetween(Impl& impl,
                                dom::Node* start,
                                std::size_t start_offset,
                                dom::Node* end,
                                std::size_t end_offset,
                                dom::Node** collapsed_node,
                                std::size_t* collapsed_offset);

// selection_binding.cpp — the Selection interface (Selection API,
// https://w3c.github.io/selection-api/).  Each document has at most one
// Selection object; it is created lazily by document.getSelection() /
// window.getSelection() and cached on Impl::selection for the binder's
// lifetime, so both entry points (and repeated calls) return the same object.
void EnsureSelectionClassRegistered(JSRuntime* rt);
void DefineSelectionPrototype(JSContext* ctx, Impl& impl);
// document.getSelection() (Selection API §Extensions to Document).  Returns
// null for documents without a browsing context (anything but the binder's
// main document).
JSValue DocGetSelection(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// element_binding.cpp — ParentNode.children implementation shared by Element
// and DocumentFragment prototypes.
JSValue ElementGetChildren(JSContext* ctx, JSValueConst this_val);
// Shared with the DocumentFragment prototype (ParentNode mixin, DOM §4.2).
JSValue ElementQuerySelector(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
ElementQuerySelectorAll(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue NamedNodeMapItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
NamedNodeMapGetNamedItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue AttrGetName(JSContext* ctx, JSValueConst this_val);
JSValue AttrGetValue(JSContext* ctx, JSValueConst this_val);
JSValue AttrSetValue(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue AttrGetNodeValue(JSContext* ctx, JSValueConst this_val);
JSValue AttrSetNodeValue(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue AttrGetOwnerElement(JSContext* ctx, JSValueConst this_val);

// ui_binding.cpp — referenced by DefineElementPrototype (element_binding.cpp).
void DefineHyperlinkAccessors(JSContext* ctx, JSValue prototype);
void DefineLocationAccessors(JSContext* ctx, JSValue location);
JSValue
ElementGetBoundingClientRect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetOffsetWidth(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetOffsetHeight(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetOffsetTop(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetOffsetLeft(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetOffsetParent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetClientWidth(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetClientHeight(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetClientTop(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetClientLeft(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetScrollTop(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetScrollTop(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetScrollLeft(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetScrollLeft(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetScrollWidth(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetScrollHeight(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetValue(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetValue(JSContext* ctx, JSValueConst this_val, JSValueConst value);
// HTMLInputElement.defaultValue: the raw `value` content attribute.  Defined
// on HTMLInputElement.prototype only.
JSValue ElementGetDefaultValue(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetDefaultValue(JSContext* ctx, JSValueConst this_val, JSValueConst value);
// HTMLInputElement.multiple: a boolean attribute reflector (email address
// lists).  Defined on HTMLInputElement.prototype only.
JSValue ElementGetMultiple(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetMultiple(JSContext* ctx, JSValueConst this_val, JSValueConst value);
// HTMLInputElement.min/max/step: string attribute reflectors used by the
// number/range/date value sanitization algorithms.  Defined on
// HTMLInputElement.prototype only.
JSValue ElementGetMin(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetMin(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetMax(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetMax(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetStep(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetStep(JSContext* ctx, JSValueConst this_val, JSValueConst value);
// Text control selection APIs (WHATWG HTML §4.10.20), defined on
// HTMLInputElement.prototype and HTMLTextAreaElement.prototype only.
JSValue ElementGetSelectionStart(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetSelectionStart(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetSelectionEnd(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetSelectionEnd(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetSelectionDirection(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetSelectionDirection(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue
ElementSetSelectionRange(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementSetRangeText(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementSelect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
// element_binding.cpp: HTMLElement.focus(), reused by input.select() (which
// focuses the control before selecting, as browsers do).
JSValue ElementFocus(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetValidity(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetWillValidate(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetValidationMessage(JSContext* ctx, JSValueConst this_val);
JSValue ElementCheckValidity(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementReportValidity(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
ElementSetCustomValidity(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetForm(JSContext* ctx, JSValueConst this_val);

// Index of a ValidityState member, used as the magic value of the prototype
// getter (the order matches the hidden fields written by
// ElementGetValidity).
enum ValidityFlag : int
{
  kValidityValueMissing = 0,
  kValidityTypeMismatch,
  kValidityPatternMismatch,
  kValidityTooLong,
  kValidityTooShort,
  kValidityRangeUnderflow,
  kValidityRangeOverflow,
  kValidityStepMismatch,
  kValidityBadInput,
  kValidityCustomError,
  kValidityValid,
  kValidityFlagCount,
};

JSValue ValidityStateGetFlag(JSContext* ctx, JSValueConst this_val, int magic);
JSValue FormCheckValidity(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue FormReportValidity(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue FormGetNoValidate(JSContext* ctx, JSValueConst this_val);
JSValue FormSetNoValidate(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetChecked(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetChecked(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetType(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetType(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetPlaceholder(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetPlaceholder(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetDisabled(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetDisabled(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetName(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetName(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetFormAction(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetFormAction(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue FormGetAction(JSContext* ctx, JSValueConst this_val);
JSValue FormSetAction(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue FormGetEnctype(JSContext* ctx, JSValueConst this_val);
JSValue FormSetEnctype(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue FormGetMethod(JSContext* ctx, JSValueConst this_val);
JSValue FormSetMethod(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue FormSubmit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue FormRequestSubmit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetHref(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetHref(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetDownload(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetDownload(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetPing(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetPing(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetAnchorUrlPart(JSContext* ctx, JSValueConst this_val, int magic);
JSValue
ElementSetAnchorUrlPart(JSContext* ctx, JSValueConst this_val, JSValueConst value, int magic);
JSValue AnchorToString(JSContext* ctx, JSValueConst this_val, int, JSValueConst*);
JSValue ElementGetTarget(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetTarget(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetRel(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetRel(JSContext* ctx, JSValueConst this_val, JSValueConst value);
// HTMLScriptElement.charset (HTML §4.12.1.2): reflects the legacy charset=""
// attribute that selects the script body's character encoding.
JSValue ElementGetCharset(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetCharset(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetSrc(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetSrc(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetSrcSet(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetSrcSet(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetSrcDoc(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetSrcDoc(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetCredentialless(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetCredentialless(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetAlt(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetAlt(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetWidth(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetWidth(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetHeight(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetHeight(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetNaturalWidth(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetNaturalHeight(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetComplete(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetCurrentSrc(JSContext* ctx, JSValueConst this_val);
JSValue ElementPlayVideo(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementPauseVideo(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue ElementGetVideoDuration(JSContext* ctx, JSValueConst this_val);
JSValue ElementGetVideoCurrentTime(JSContext* ctx, JSValueConst this_val);
JSValue ElementSetVideoCurrentTime(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue ElementGetVideoPaused(JSContext* ctx, JSValueConst this_val);

// ui_binding.cpp: the Audio() media-element factory (HTML §4.8.12).
void InstallAudioGlobal(JSContext* ctx, Impl& impl);

// document_binding.cpp
JSValue DOMParserConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);
JSValue
DOMParserParseFromString(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
XMLSerializerConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);
JSValue
XMLSerializerSerializeToString(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue DocumentImplementationHasFeature(JSContext* ctx,
                                         JSValueConst this_val,
                                         int argc,
                                         JSValueConst* argv);
JSValue DocumentImplementationCreateHTMLDocument(JSContext* ctx,
                                                 JSValueConst this_val,
                                                 int argc,
                                                 JSValueConst* argv);

// event_binding.cpp
JSValue
MutationObserverConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);
JSValue
MutationObserverObserve(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
MutationObserverDisconnect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
MutationObserverTakeRecords(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue EventConstructor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue CustomEventConstructor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// global_binding.cpp
const char* NavigatorPlatform();
JSValue TimerCreate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic);
JSValue TimerClear(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic);
JSValue WindowAddEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
WindowRemoveEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue WindowDispatchEvent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
WindowRequestAnimationFrame(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
WindowCancelAnimationFrame(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue WindowScrollTo(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue WindowScrollBy(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue WindowScrollOffsetGetter(JSContext* ctx, JSValueConst this_val, int magic);

// window.innerWidth / innerHeight / outerWidth / outerHeight /
// devicePixelRatio.  magic selects the value (0 = width, 1 = height,
// 2 = outerHeight, 3 = device pixel ratio); the viewport comes from
// PageApis::viewport_size (the renderer's layout viewport).
JSValue WindowViewportGetter(JSContext* ctx, JSValueConst this_val, int magic);
JSValue WindowGetComputedStyle(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue WindowMatchMedia(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue WindowGetClosed(JSContext* ctx, JSValueConst this_val);
void InstallCustomElementRegistry(JSContext* ctx, JSValue global);
void InstallCrypto(JSContext* ctx, JSValue global);
void EnsureUrlSearchParamsClassRegistered(JSRuntime* rt);
void ForgetUrlSearchParamsRuntime(JSRuntime* rt);

// platform_binding.cpp — TextEncoder/TextDecoder, atob/btoa, queueMicrotask,
// reportError and CSS (escape/supports).
void DefinePlatformGlobals(JSContext* ctx);
void InstallStructuredClone(Impl& impl, JSValue global);
JSValue CloneScriptValue(Impl& impl, JSValueConst value, JSValueConst transfer = JS_UNDEFINED);
void ForgetPlatformRuntime(JSRuntime* rt);
void InstallUrlSearchParamsGlobal(JSContext* ctx, JSValue global);
void InstallUrlGlobal(JSContext* ctx, JSValue global);
void ForgetFormDataRuntime(JSRuntime* rt);
void InstallFormDataGlobal(JSContext* ctx, JSValue global);
void InstallMessageChannelGlobals(JSContext* ctx, JSValue global, Impl& impl);
void ForgetMessageChannelRuntime(JSRuntime* rt);
void CloseMessagePorts(Impl& impl);
int RunPendingMessagePortTasks(Impl& impl);
void InstallEventTargetGlobal(JSContext* ctx, JSValue global, Impl& impl);
void ForgetEventTargetRuntime(JSRuntime* rt);

// Creates a genuine EventTarget instance whose prototype is |prototype| (it
// should chain to Impl::event_target_proto so the listener methods resolve).
// Bindings whose spec interface inherits EventTarget (Performance, ...) use
// this instead of a plain object so that
// `EventTarget.prototype.addEventListener.call(object, ...)` and
// `object instanceof EventTarget` behave like in a real browser.
JSValue CreateEventTargetInstance(JSContext* ctx, JSValueConst prototype);
// AbortController/AbortSignal (abort_binding.cpp).
void InstallAbortGlobals(JSContext* ctx, JSValue global, Impl& impl);
void ForgetAbortRuntime(JSRuntime* rt);
// IntersectionObserver (intersection_observer_binding.cpp).
void InstallIntersectionObserverGlobal(JSContext* ctx, JSValue global, Impl& impl);
// Recomputes every live IntersectionObserver of |ctx| (scroll / layout
// driven; see intersection_observer_binding.cpp).  Returns true when any
// observer was live (callers use this to know whether script callbacks may
// have run).
bool RefreshIntersectionObservers(JSContext* ctx);
void ForgetIntersectionObserverRuntime(JSRuntime* rt);
void InstallHeadersGlobal(JSContext* ctx, JSValue global);
void ForgetHeadersRuntime(JSRuntime* rt);
JSValue MakeHeaders(JSContext* ctx,
                    const std::vector<std::pair<std::string, std::string>>& entries);
void InstallResponseGlobal(JSContext* ctx, JSValue global);
JSValue MakeResponse(JSContext* ctx, const FetchResponse& response, std::string_view request_url);
JSValue HistoryBack(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue HistoryForward(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue HistoryGo(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue HistoryPushState(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue HistoryReplaceState(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue HistoryGetLength(JSContext* ctx, JSValueConst this_val);
JSValue HistoryGetState(JSContext* ctx, JSValueConst this_val);
JSValue PerformanceNow(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue PerformanceGetEntries(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
PerformanceGetEntriesByType(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
PerformanceGetEntriesByName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue PerformanceMark(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue PerformanceMeasure(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue PerformanceClearMarks(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue
PerformanceClearMeasures(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue PerformanceSetResourceTimingBufferSize(JSContext* ctx,
                                               JSValueConst this_val,
                                               int argc,
                                               JSValueConst* argv);
JSValue PerformanceClearResourceTimings(JSContext* ctx,
                                        JSValueConst this_val,
                                        int argc,
                                        JSValueConst* argv);
JSValue UIEventConstructor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocationHrefGetter(JSContext* ctx, JSValueConst this_val);
JSValue LocationHrefSetter(JSContext* ctx, JSValueConst this_val, JSValueConst value);
JSValue LocationPropGetter(JSContext* ctx, JSValueConst this_val, int magic);
JSValue LocationPropSetter(JSContext* ctx, JSValueConst this_val, JSValueConst value, int magic);
JSValue LocationAssign(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocationReplace(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocationReload(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocationToString(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// storage_binding.cpp
JSValue LocalStorageGetItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocalStorageSetItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocalStorageRemoveItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocalStorageClear(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocalStorageKey(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue LocalStorageLength(JSContext* ctx, JSValueConst this_val);
JSValue JsFetch(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue BlobConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);
JSValue UrlCreateObjectUrl(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue UrlRevokeObjectUrl(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue IdbOpen(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue IdbDeleteDatabase(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// impl.cpp — new Image([width[, height]]) creates a detached <img> element.
JSValue ImageConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);

// ---------------------------------------------------------------------------
// XMLHttpRequest (xhr_binding.cpp).
//
// State lives in the wrapper attached to each JS object; the wrapper owns
// the handler/listener JSValues and frees them in its finalizer.
// ---------------------------------------------------------------------------

struct XhrWrapper
{
  Impl* impl = nullptr;
  std::string method; // uppercased by open()
  std::string url;    // absolute after open() resolution
  bool async_requested = true;
  std::vector<std::pair<std::string, std::string>> request_headers;
  int ready_state = 0; // UNSENT .. DONE (DOM Standard §5.1)
  int status = 0;
  std::string status_text;
  std::string response_text;
  std::string response_url;
  std::string response_type;
  // The XMLHttpRequest withCredentials / timeout IDL attributes are
  // writable; both are accepted-but-inert for now (the engine sends no
  // cookies/none per same-origin fetch rules yet — see the compatibility
  // matrix).  jQuery's transport assigns xhrFields entries onto the object
  // (withCredentials: true), so a read-only property broke bilibili's
  // tracker script with "no setter for property".
  bool with_credentials = false;
  double timeout_ms = 0;
  std::vector<std::pair<std::string, std::string>> response_headers;
  JSValue on_ready_state_change = JS_UNDEFINED;
  JSValue on_load = JS_UNDEFINED;
  JSValue on_error = JS_UNDEFINED;
  JSValue on_abort = JS_UNDEFINED;
  // addEventListener("load"|"error"|"readystatechange"|"abort", fn) entries.
  std::vector<std::pair<std::string, JSValue>> listeners;
  // Deferred (async) completion: send() already fetched the response into the
  // pending_* payload, but the DONE transition and the readystatechange/
  // load|error events wait for the next Impl::RunPendingTimers pump so
  // handlers assigned after send() observe them (browser task semantics).
  bool pending_delivery = false;
  bool pending_network_error = false;
  int pending_status = 0;
  std::string pending_status_text;
  std::string pending_response_text;
  std::string pending_response_url;
  std::vector<std::pair<std::string, std::string>> pending_response_headers;
};

void EnsureXhrClassRegistered(JSRuntime* rt);
XhrWrapper* UnwrapXhr(JSValueConst value);

void InstallXhrGlobal(JSContext* ctx, Impl& impl);

// websocket_binding.cpp — WebSocket (RFC 6455) global.  The receive thread
// only enqueues events; PumpWebSocketEvents (called from RunPendingTimers)
// drains them on the JS thread.  ShutdownWebSockets stops the I/O threads
// before the binder is torn down.
void InstallWebSocketGlobal(JSContext* ctx, Impl& impl);
int PumpWebSocketEvents(Impl& impl);

// xhr_binding.cpp — delivers queued async XMLHttpRequest completions
// (readystatechange + load|error) on the runtime's thread; called from
// Impl::RunPendingTimers.  Returns the number of deliveries, so the
// timer-until-quiet loops keep pumping while a completion was consumed.
int PumpXhrCompletions(Impl& impl);
void ShutdownWebSockets(Impl& impl);

// canvas_binding.cpp — minimal HTML Canvas 2D context.
extern std::mutex g_canvas_class_mutex;
extern std::unordered_set<JSRuntime*> g_canvas_class_registered;
void EnsureCanvasClassRegistered(JSRuntime* rt);
void DefineCanvasPrototype(JSContext* ctx, Impl& impl);

// ---------------------------------------------------------------------------
// Impl — the binder's per-document state (was file-local to dom_binding.cpp).
// ---------------------------------------------------------------------------

struct Impl
{
  dom::Document& document;
  ScriptEngine engine;
  JSContext* ctx = nullptr;
  JSAtom iterator_symbol = JS_ATOM_NULL;

  // Prototypes (own references, freed in the destructor).
  JSValue node_proto = JS_UNDEFINED;
  JSValue element_proto = JS_UNDEFINED;
  JSValue character_data_proto = JS_UNDEFINED;
  JSValue document_type_proto = JS_UNDEFINED;
  JSValue text_proto = JS_UNDEFINED;
  JSValue comment_proto = JS_UNDEFINED;
  JSValue document_proto = JS_UNDEFINED;
  JSValue fragment_proto = JS_UNDEFINED;
  JSValue style_proto = JS_UNDEFINED;
  JSValue event_proto = JS_UNDEFINED;
  JSValue custom_event_proto = JS_UNDEFINED;
  JSValue message_event_proto = JS_UNDEFINED;
  JSValue event_target_proto = JS_UNDEFINED;
  JSValue abort_signal_proto = JS_UNDEFINED;
  JSValue abort_controller_proto = JS_UNDEFINED;
  JSValue intersection_observer_proto = JS_UNDEFINED;
  JSValue class_list_proto = JS_UNDEFINED;
  JSValue node_list_proto = JS_UNDEFINED;
  JSValue html_collection_proto = JS_UNDEFINED;
  JSValue named_node_map_proto = JS_UNDEFINED;
  JSValue attr_proto = JS_UNDEFINED;
  JSValue tree_walker_proto = JS_UNDEFINED;
  JSValue range_proto = JS_UNDEFINED;
  JSValue selection_proto = JS_UNDEFINED;
  // The document's Selection singleton (Selection API).  Created lazily by
  // getSelection() and owned here for the binder's lifetime: the stable
  // identity is what makes window.getSelection() === document.getSelection().
  // The wrapper behind it stores the anchor/focus and range snapshots.
  JSValue selection = JS_UNDEFINED;
  JSValue mutation_observer_proto = JS_UNDEFINED;
  JSValue dom_parser_proto = JS_UNDEFINED;
  JSValue xml_serializer_proto = JS_UNDEFINED;
  JSValue dom_implementation_proto = JS_UNDEFINED;
  JSValue html_base_element_proto = JS_UNDEFINED;
  JSValue html_script_element_proto = JS_UNDEFINED;
  JSValue html_anchor_element_proto = JS_UNDEFINED;
  JSValue html_area_element_proto = JS_UNDEFINED;
  JSValue html_iframe_element_proto = JS_UNDEFINED;
  JSValue html_form_element_proto = JS_UNDEFINED;
  JSValue html_button_element_proto = JS_UNDEFINED;
  JSValue html_input_element_proto = JS_UNDEFINED;
  JSValue html_text_area_element_proto = JS_UNDEFINED;
  JSValue html_select_element_proto = JS_UNDEFINED;
  JSValue html_image_element_proto = JS_UNDEFINED;
  JSValue html_media_element_proto = JS_UNDEFINED;
  JSValue html_video_element_proto = JS_UNDEFINED;
  JSValue html_template_element_proto = JS_UNDEFINED;
  JSValue html_details_element_proto = JS_UNDEFINED;
  JSValue html_canvas_element_proto = JS_UNDEFINED;
  JSValue canvas_2d_proto = JS_UNDEFINED;
  JSValue svg_element_proto = JS_UNDEFINED;
  JSValue xhr_proto = JS_UNDEFINED;
  JSValue message_port_proto = JS_UNDEFINED;
  JSValue css_style_sheet_proto = JS_UNDEFINED;
  JSValue css_rule_proto = JS_UNDEFINED;
  JSValue window = JS_UNDEFINED;
  // Private built-ins captured before scripts can replace constructors and accessors.
  JSValue clone_intrinsics = JS_UNDEFINED;

  struct MessagePortTask
  {
    std::weak_ptr<void> endpoint;
    // A fully cloned value in this port's realm. Owned until delivery or close.
    JSValue data = JS_UNDEFINED;
    // Strong reference to the receiving port's JS object.  A pending message
    // must keep its port alive even when nothing else references the
    // MessageChannel (San's nextTick and other schedulers create a channel,
    // post, and drop every JS reference in the same turn).  Released by the
    // pump once the task is delivered or discarded.
    JSValue receiver = JS_UNDEFINED;
  };
  std::vector<MessagePortTask> message_port_tasks;
  std::vector<std::weak_ptr<void>> message_port_endpoints;
  std::unordered_map<std::string, std::string> session_storage;

  // Wrapper registry: node -> kept-alive wrapper (JS_DupValue'd).  Wrappers
  // live for the binder's lifetime so a detached node can never dangle.
  std::unordered_map<const dom::Node*, JSValue> wrappers;
  // Stable order for disconnected trees within this binder. Never expose
  // native address order through compareDocumentPosition().
  std::unordered_map<const dom::Node*, std::size_t> root_order;
  std::unordered_map<const dom::Element*, JSValue> canvas_contexts;

  // setCustomValidity messages, keyed by the element.  Nodes are kept alive by
  // the binder (the document, |created| and |retained|), so the addresses are
  // stable for the binder's lifetime; the table is cleared with it.
  std::unordered_map<const dom::Element*, std::string> custom_validity;

  // Nodes created via createElement/createTextNode/cloneNode and not yet in a
  // tree.  Owned here until appended into the document.
  std::unordered_map<dom::Node*, std::unique_ptr<dom::Node>> created;

  // Nodes removed from a tree (and their subtrees).  Owned here so JS-held
  // wrappers keep pointing at valid memory; freed when the binder dies.
  std::vector<std::unique_ptr<dom::Node>> retained;

  // <script> elements whose "already started" flag is set (WHATWG HTML
  // §4.12.1).  This covers parser-created scripts (executed by the document
  // load pass, never by the insertion hook), scripts inserted by fragment
  // parsing APIs such as innerHTML (which must never execute), and every
  // dynamically inserted script the binder has already dispatched.  Keyed by
  // element pointer: nodes stay alive for the binder's lifetime (|created| or
  // |retained|), so a removed-and-reinserted script is still recognised.
  std::unordered_set<const dom::Element*> started_scripts;

  // Live NodeList/HTMLCollection objects (childNodes, children,
  // getElementsByTagName/ClassName, document.forms/images/links/scripts).
  //
  // Unlike a snapshot array, a live collection is a persistent QuickJS Array
  // whose contents are re-queried (its stored query re-run against its root)
  // on every JS DOM mutation — see MarkDomDirty, which calls
  // RefreshLiveCollections().  Wrapper identity is preserved because
  // WrapNode() returns the cached wrapper for a live node.  querySelectorAll
  // stays a static snapshot (MakeElementArray); this machinery is only for
  // the spec-live collections.
  enum class LiveKind
  {
    kChildNodes,
    kChildren,
    kTagName,
    kClassName,
    kForms,
    kImages,
    kLinks,
    kScripts
  };
  struct LiveCollection
  {
    dom::Node* root = nullptr;
    LiveKind kind = LiveKind::kChildNodes;
    std::string arg;
    JSValue array = JS_UNDEFINED; // owned reference
  };
  std::vector<LiveCollection> live_collections;

  // Timers (setTimeout/setInterval).  Callback JSValues are Dup'd; a timer
  // created with the legacy string form (HTML §8.6 TimerHandler is
  // "DOMString or Function") keeps its source in |code| and is evaluated as a
  // classic script in the global scope when it fires.
  struct Timer
  {
    int64_t id = 0;
    JSValue callback = JS_UNDEFINED;
    std::string code;
    std::chrono::steady_clock::time_point due;
    std::chrono::milliseconds interval{0};
    bool repeating = false;
  };
  std::vector<Timer> timers;
  int64_t next_timer_id = 1;

  // requestAnimationFrame callbacks.  Queued during a script run; the pump
  // (RunPendingTimers) moves them to |raf_pending| and invokes each with a
  // timestamp.  Callbacks are Dup'd.
  //
  // |raf_pending| is the live working list while a frame is being served:
  // cancelAnimationFrame() may be called from inside a callback, so it marks
  // the entry |cancelled| instead of erasing it (erasing would invalidate the
  // pump's iteration and free a callback the pump is about to free again).
  struct RafEntry
  {
    int64_t id = 0;
    JSValue callback = JS_UNDEFINED;
    bool cancelled = false;
  };
  std::vector<RafEntry> raf_queue;
  std::vector<RafEntry> raf_pending;
  // Cap on callbacks served per pump turn.  Default: unlimited, i.e. the
  // pre-budget behaviour.  A/B on a real page (see
  // docs/development/perf-baselines.md) showed the budget cutting the longest
  // turn by about 30% while sometimes doubling the summed turn time, because
  // interleaving makes the page recompute layout between batches; whether that
  // trade is worth it depends on whether frames actually advance, which the GUI
  // steady-state harness measures.  Until it says otherwise the default is off.
  std::size_t raf_per_turn_limit = 0;
  // Wall-clock budget for one turn's requestAnimationFrame callbacks; 0 means
  // unlimited (see DomBinder::SetTurnBudgetMs).
  int turn_budget_ms = 0;
  // Timer ids cancelled since the current turn's due snapshot was taken.  The
  // snapshot copies the due timers before any callback runs, so a callback that
  // calls clearTimeout() for another due timer cannot reach the snapshot entry;
  // without this set that timer would still fire -- and, since a deferred timer
  // is put back into |timers|, a cancelled one would even be resurrected.
  // Cleared at the start of every turn.
  std::unordered_set<int> cleared_timer_ids;
  int64_t next_raf_id = 1;

  // Async XMLHttpRequest completions queued by send() (the transport itself
  // is synchronous; delivery is a later task).  RunPendingTimers drains the
  // queue -- PumpXhrCompletions -- so every pump site gets the DONE
  // transition without extra wiring.  |self| is a Dup'd reference keeping
  // the XHR object alive until its events fire.
  struct PendingXhrCompletion
  {
    XhrWrapper* wrapper = nullptr;
    JSValue self = JS_UNDEFINED;
    bool network_error = false;
  };
  std::vector<PendingXhrCompletion> pending_xhr_completions;

  // window.matchMedia listeners: one entry per registered callback, scoped to
  // the MediaQueryList it was registered on.  Re-evaluated and fired on
  // NotifyMediaChanged() (called by the browser layer when the viewport's
  // media state changes).  Callbacks are Dup'd and released in the destructor.
  struct MediaListener
  {
    JSValue list = JS_UNDEFINED; // the MediaQueryList object (owned)
    std::string query;
    bool matched = false;            // last known match state
    JSValue callback = JS_UNDEFINED; // dup'd listener fn
  };
  std::vector<MediaListener> media_listeners;
  // Re-checks every registered MediaQueryList against the current media state
  // and fires a synthetic "change" Event on those whose matches flipped.
  void RefreshMediaListeners();

  // performance.now() origin (steady clock at binder construction).
  std::chrono::steady_clock::time_point performance_origin = std::chrono::steady_clock::now();
  // User Timing (User Timing L3) entry buffer.  Marks and measures are recorded
  // in creation order and exposed through performance.getEntries*(); the
  // navigation entry is synthesised on demand and is not stored here.
  struct UserTimingEntry
  {
    std::string name;
    std::string entry_type; // "mark" or "measure"
    double start_time = 0.0;
    double duration = 0.0;
  };
  std::vector<UserTimingEntry> user_timing_entries;
  // performance.timing.navigationStart (wall-clock epoch ms at construction).
  double navigation_start_epoch_ms = 0.0;
  // performance.setResourceTimingBufferSize() limit.  The engine does not
  // produce resource timing entries yet, so the value is stored but has no
  // observable effect until entries exist.
  std::size_t resource_timing_buffer_size = 250;

  // Event listeners: node -> (type -> listeners).  Keyed by node (elements
  // and the document; window-level listeners are stored under the document,
  // since the window and the document are the same event target here).
  // Callbacks are Dup'd; nodes stay alive through |wrappers|/|retained| for
  // the binder's life.  Capture/once options are honored by dispatch.
  struct Listener
  {
    JSValue callback = JS_UNDEFINED;
    bool capture = false;
    bool once = false;
  };
  using ListenerMap = std::unordered_map<std::string, std::vector<Listener>>;
  std::unordered_map<const dom::Node*, ListenerMap> listeners;

  // Element IDL event handlers (element.oninput = fn). These cannot live on
  // the wrapper itself because reading the property would re-enter its
  // prototype accessor.
  std::unordered_map<const dom::Node*, std::unordered_map<std::string, JSValue>> event_handlers;

  struct MutationRecord
  {
    std::string type;
    dom::Node* target = nullptr;
    std::vector<dom::Node*> added_nodes;
    std::vector<dom::Node*> removed_nodes;
    std::string attribute_name;
    std::optional<std::string> old_value = std::nullopt;
    dom::Node* previous_sibling = nullptr;
    dom::Node* next_sibling = nullptr;
  };
  struct MutationOptions
  {
    dom::Node* target = nullptr;
    bool child_list = false;
    bool attributes = false;
    bool character_data = false;
    bool subtree = false;
    bool attribute_old_value = false;
    bool character_data_old_value = false;
    std::optional<std::unordered_set<std::string>> attribute_filter;
  };
  struct MutationObserver
  {
    JSValue callback = JS_UNDEFINED;
    JSValue self = JS_UNDEFINED;
    std::vector<MutationOptions> registrations;
    std::vector<MutationRecord> records;
    // takeRecords() empties the queue but leaves the observer in the notify set.
    bool pending = false;
  };
  std::vector<MutationObserver> mutation_observers;
  bool mutation_job_queued = false;
  // Set while a selectionchange event is being dispatched.  The Selection API
  // queues the event as a task and coalesces changes; this synchronous
  // approximation (see selection_binding.cpp) uses the flag to keep a listener
  // that mutates the selection from re-entering the dispatch.
  bool dispatching_selection_change = false;

  void RecordChildListMutation(dom::Node* target,
                               std::vector<dom::Node*> added,
                               std::vector<dom::Node*> removed,
                               dom::Node* previous = nullptr,
                               dom::Node* next = nullptr);
  // Call before the mutation. Only observers requesting the old value need a copy.
  void RecordAttributeMutation(dom::Element* target, std::string_view attribute_name);
  // Plain reflected attributes. nullopt removes, an empty string is a value.
  void SetReflectedAttribute(dom::Element& element,
                             std::string_view name,
                             std::optional<std::string_view> value);
  void RecordCharacterDataMutation(dom::Node* target);
  void QueueMutation(const MutationRecord& record,
                     std::optional<std::string_view> old_value = std::nullopt);
  void DeliverMutationObservers();

  // Set whenever a JS DOM mutation runs (textContent/attribute/style/node
  // tree edits).  The browser layer reads it after dispatching user
  // interaction events to decide whether to re-run the style cascade/layout,
  // so on-screen updates from event handlers are reflected promptly.
  bool dom_dirty_ = false;
  // Monotonic counter bumped by every DOM mutation batch (see MarkDomDirty /
  // MarkAttrDirty / MarkDomMediaDirty).  Unlike |dom_dirty_| it is not
  // consumed by TakeDomDirty(), so a caller can observe "did anything change
  // since I last looked?" without stealing the flag the browser layer needs
  // (the headless settle loop uses it to stop waiting on pages that only run
  // polling timers).
  std::uint64_t dom_mutation_version_ = 0;
  // True additionally when the mutation can change the cascade's outcome
  // (classes, style, structural edits, non-media attributes).  Media-loading
  // attributes (src/srcset/sizes/loading/decoding) only change which bytes an
  // element loads: lazy-loading pages assign img.src on every scroll frame,
  // and re-running the full restyle+relayout for each assignment froze real
  // pages (measured >600 ms per pass on bilibili).
  bool style_dirty_ = false;
  bool style_flushed_ = false;
  void EnsureLayoutForRead()
  {
    if (style_dirty_ && !style_flushed_ && apis.flush_layout) {
      apis.flush_layout(full_restyle_ || style_dirty_roots_.empty(), style_dirty_roots_);
      style_flushed_ = true;
    }
  }
  // Scoped-restyle tracking (see StyleEngine::RestyleAffected).  An
  // attribute mutation whose attribute can only affect the CASCADE (class,
  // style, id, ...) records its element in |style_dirty_roots_|; every other
  // mutation (node tree edits, text edits, geometry attributes the layout
  // engine reads directly) is conservative and sets |full_restyle_|, which
  // makes the browser run the full ApplyStyles path.
  bool full_restyle_ = false;
  std::vector<const dom::Element*> style_dirty_roots_;
  // Called by every JS DOM mutation handler (child list, attributes, class,
  // innerHTML, text content).  Setting the dirty flag lets the browser layer
  // re-run the style cascade; refreshing the live collections (childNodes /
  // children / getElementsBy* / forms / images / links / scripts) is what makes
  // them spec-live rather than a snapshot taken at access time.  Conservative:
  // assumes the mutation may be structural and takes the full restyle path.
  void MarkDomDirty(const dom::Node* mutated = nullptr)
  {
    dom_dirty_ = true;
    style_dirty_ = true;
    style_flushed_ = false;
    full_restyle_ = true;
    ++dom_mutation_version_;
    RefreshLiveCollections(mutated);
  }
  // An attribute write with a known name.  Style-only attributes (the
  // allowlist below) keep the batch on the scoped-restyle path; anything
  // else (value/size/rows/width/... -- attributes the layout engine reads
  // directly, and any unknown name) falls back to the conservative full
  // restyle.
  void MarkAttrDirty(const dom::Element* element, std::string_view name)
  {
    if (IsMediaLoadingAttribute(name)) {
      MarkDomMediaDirty(element);
      return;
    }
    if (!IsStyleOnlyAttribute(name)) {
      MarkDomDirty(element);
      return;
    }
    dom_dirty_ = true;
    style_dirty_ = true;
    style_flushed_ = false;
    ++dom_mutation_version_;
    if (element != nullptr) {
      style_dirty_roots_.push_back(element);
    }
    RefreshLiveCollections(element);
  }
  // Attribute names that can only change the cascade, never the geometry the
  // layout engine derives outside the cascade.  data-* and aria-* are
  // style-only as a family (the engine reads no layout geometry from them).
  static bool IsStyleOnlyAttribute(std::string_view name)
  {
    if (name.starts_with("data-") || name.starts_with("aria-")) {
      return true;
    }
    return name == "class" || name == "id" || name == "style" || name == "title" ||
           name == "lang" || name == "dir" || name == "hidden" || name == "role" ||
           name == "tabindex" || name == "translate" || name == "contenteditable" ||
           name == "spellcheck";
  }
  // Media-loading attribute names: the element's src family.  They feed the
  // late-fetch pass but not the cascade (attribute selectors on src are not a
  // real-world styling pattern; the alternative costs a full restyle per
  // lazily-loaded image).
  static bool IsMediaLoadingAttribute(std::string_view name)
  {
    return name == "src" || name == "srcset" || name == "sizes" || name == "loading" ||
           name == "decoding";
  }
  // A media-source change: the late-fetch pass must run, the style engine can
  // be skipped.
  void MarkDomMediaDirty(const dom::Node* mutated = nullptr)
  {
    dom_dirty_ = true;
    ++dom_mutation_version_;
    RefreshLiveCollections(mutated);
  }
  std::uint64_t DomMutationVersion() const
  {
    return dom_mutation_version_;
  }
  bool TakeDomDirty()
  {
    const bool dirty = dom_dirty_;
    dom_dirty_ = false;
    return dirty;
  }
  // What a style-relevant mutation batch needs: the full ApplyStyles path
  // (conservative mutations), or a scoped restyle of |roots| (attribute-only
  // batches).  Consumes the batch.
  DomBinder::StyleDirtyScope TakeStyleDirtyScope()
  {
    DomBinder::StyleDirtyScope out;
    out.dirty = style_dirty_;
    out.already_applied = style_flushed_;
    out.full_restyle = full_restyle_;
    out.roots = std::move(style_dirty_roots_);
    style_dirty_ = false;
    style_flushed_ = false;
    full_restyle_ = false;
    style_dirty_roots_.clear();
    return out;
  }
  bool TakeStyleDirty()
  {
    return TakeStyleDirtyScope().dirty;
  }

  // The <script> element whose body is currently executing (WHATWG HTML
  // §4.12.1 document.currentScript); null outside of classic script
  // execution.  Set/cleared by the browser layer around each script body.
  dom::Element* current_script = nullptr;
  void SetCurrentScript(dom::Element* element)
  {
    current_script = element;
  }

  // The DomBinder that owns this Impl.  Set by the DomBinder constructor so
  // the insertion hook can hand |apis.execute_script_element| a binder
  // reference (the PageApis callback signature takes one).
  DomBinder* owner = nullptr;

  // Marks every <script> in |root|'s subtree as already started without
  // running it.  Called for the document at binder construction (those are
  // parser-created scripts) and for fragments obtained from innerHTML /
  // insertAdjacentHTML before they are adopted into the tree.
  void MarkScriptsAlreadyStarted(dom::Node& root);

  // WHATWG HTML §4.12.1: for each <script> that just became connected through
  // |added|, prepare (execute) it once.  Nodes that are not connected to this
  // binder's document are skipped: a subtree inserted into a detached tree
  // runs later, when the tree itself is connected.
  void PrepareConnectedScripts(const std::vector<dom::Node*>& added);

  // DOMImplementation object (document.implementation): a small subset of
  // the DOM Core contract used by script bootstraps and legacy libraries.
  JSValue document_implementation = JS_UNDEFINED;

  // Optional browser Web APIs (localStorage/fetch) wired by the browser layer.
  PageApis apis;

  // The binder's view of the current document URL.  Seeded from
  // |apis.location_href| at construction and kept in sync by history
  // pushState/replaceState, so location.href / document.URL / baseURI follow
  // script-driven history updates for the binder's whole lifetime.  Reads
  // prefer this over calling apis.location_href() (which returns the captured
  // page-load URL and would go stale).
  std::string document_url;
  // Current entry only. Owned by this realm and stable across getter calls.
  JSValue history_state = JS_NULL;
  [[nodiscard]] std::string ResolvePageUrl(const std::string& raw) const;
  [[nodiscard]] std::string ResolveResourceUrl(const std::string& raw) const;

  // document.domain after a script relaxed it (empty = not relaxed).  The
  // legacy setter only accepts a suffix of the document's host; the value is
  // reported back by the getter.  Origin/security checks keep using the real
  // page origin — see the note in document_binding.cpp.
  std::string document_domain;

  // -------------------------------------------------------------------------
  // window.indexedDB state.  Handles back the JS object model (databases,
  // transactions, object stores) and keep their C++ state alive for the
  // binder's lifetime; JS objects reference them by index.
  // -------------------------------------------------------------------------
  struct IdbStoreInfo
  {
    std::string name;
    std::string key_path; // "" = out-of-line keys
    bool auto_increment = false;
  };
  struct IdbHandle
  {
    enum class Kind
    {
      kDatabase,
      kTransaction,
      kObjectStore
    };
    Kind kind = Kind::kDatabase;
    std::string db_name;
    std::string store_name;
    std::string mode; // transactions: readonly/readwrite/versionchange
    bool upgrade = false;
    bool aborted = false;
    bool completed = false;
    int64_t version = 0;
    std::vector<IdbStoreInfo> stores; // databases
    int db_handle = -1;               // transactions/stores → owning database
    int tx_handle = -1;               // stores → owning transaction
    int pending = 0;                  // transactions: outstanding requests
    JSValue object = JS_UNDEFINED;    // the JS object this handle backs (dup'd)
  };
  struct IdbRequest
  {
    bool is_open = false;
    bool is_delete_db = false;
    std::string db_name;
    int64_t requested_version = 0;
    int tx_handle = -1;
    std::string error_name;
    std::string error_message;
    std::optional<std::string> result_json;
    bool has_result = false;
  };
  std::vector<std::shared_ptr<IdbHandle>> idb_handles;
  std::vector<std::shared_ptr<IdbRequest>> idb_requests;

  explicit Impl(dom::Document& doc, const PageApis& page_apis);
  ~Impl();

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  JSValue WrapNode(dom::Node* node);
  JSValue WrapAttribute(dom::Element* element, std::string_view name);
  JSValue PrototypeFor(const dom::Node* node) const;
  JSValue MakeNodeArray(const std::vector<dom::Node*>& nodes);
  JSValue MakeElementArray(const std::vector<dom::Element*>& elements);
  JSValue MakeHtmlCollection(const std::vector<dom::Element*>& elements);

  // Live collection support (see the LiveCollecton member block above):
  // builds a fresh Array carrying the live query, re-queries it on mutation,
  // and releases it in the destructor.
  JSValue MakeLiveCollection(dom::Node* root, LiveKind kind, const std::string& arg);
  std::vector<dom::Node*> QueryLive(dom::Node* root, LiveKind kind, const std::string& arg) const;
  // Re-queries the live collections (childNodes / children / getElementsBy*,
  // document.forms/images/links/scripts) so they stay spec-live.  |mutated|,
  // when given, scopes the work: a collection whose root is not the mutated
  // node or one of its ancestors cannot change, so it is skipped (real pages
  // hold dozens of collections and mutate the DOM thousands of times per
  // hydration burst — eager refresh of all of them cost seconds of CPU).
  void RefreshLiveCollections(const dom::Node* mutated = nullptr);
  void DetachLiveCollections();

  // Creates an Event object (class wrapper + event_proto prototype).
  JSValue MakeEvent(std::string type, bool bubbles, bool cancelable);
  // Creates a KeyboardEvent-carrying Event with key/code strings.
  JSValue MakeKeyboardEvent(
      std::string type, bool bubbles, bool cancelable, std::string key, std::string code);
  // Creates a pointer (MouseEvent) carrying Event with client coordinates.
  JSValue MakeMouseEvent(std::string type,
                         bool bubbles,
                         bool cancelable,
                         double client_x,
                         double client_y,
                         int button);
  // Creates a wheel Event carrying a vertical scroll delta.
  JSValue MakeWheelEvent(std::string type, bool bubbles, bool cancelable, double delta_y);
  // Dispatches a cancelable pointer event to |node|; returns whether NOT
  // canceled.
  bool DispatchMouseToNode(
      dom::Node* node, std::string_view type, double client_x, double client_y, int button);
  // Dispatches a cancelable wheel event to |node|; returns whether NOT canceled.
  bool DispatchWheelToNode(dom::Node* node, std::string_view type, double delta_y);
  // Dispatches a non-bubbling focus/blur (or bubbling focusin/focusout)
  // event to |node|.
  void DispatchFocusToNode(dom::Node* node, std::string_view type);
  // Runs the UI Events focus sequence for a focus change from |previous| to
  // |next| (blur/focusout on |previous|, focus/focusin on |next|); see
  // DomBinder::PerformFocusUpdate.
  void PerformFocusUpdate(dom::Element* previous, dom::Element* next);
  // Dispatches a bubbling "input" event to |node|.
  void DispatchInputToNode(dom::Node* node);
  // Dispatches a cancelable, non-bubbling "invalid" event to |node|.
  void DispatchInvalidToNode(dom::Node* node);
  // Constraint-validation helpers (rules live in html::form_validation).
  std::string CustomValidityMessage(const dom::Element& element) const;
  void SetCustomValidity(dom::Element& element, std::string message);
  std::vector<dom::Element*> InvalidFormControls(dom::Element& form) const;
  bool CheckControlValidity(dom::Element& element);
  bool CheckFormValidity(dom::Element& form);
  // Fires the element's global event handler (element.onclick/oninput/...),
  // whether set via JS (IDL) or a content attribute (on*="code"), during
  // dispatch for every element on the propagation path.
  void FireEventHandler(dom::Node* node, EventWrapper* w, JSValue event, int phase);
  // Runs one event through capture -> target -> bubble propagation over the
  // ancestor path of |target|.  |event| must be an Event object (the opaque
  // wrapper's state is mutated).  Listeners run synchronously; the event's
  // target/currentTarget/eventPhase are updated along the way.  Returns false
  // when the event was canceled (dispatchEvent must return false then).
  bool DispatchPropagated(dom::Node* target, JSValue event);

  void TakeOwnership(dom::Node* node, std::unique_ptr<dom::Node> owned);
  std::unique_ptr<dom::Node> DetachChild(dom::Node& child);
  std::unique_ptr<dom::Node> ReleaseOwned(dom::Node* node);

  int RunPendingTimers(DomBinder::TurnBreakdown* breakdown = nullptr);
  void SetRafPerTurnLimit(std::size_t limit);
  std::size_t raf_per_turn_limit_value() const;
  void SetTurnBudgetMs(int budget_ms);
  int RunPendingRaf();
  std::optional<std::chrono::steady_clock::time_point> NextTimerDeadline() const;
  void DispatchToNode(dom::Node* node, std::string_view type);
  // Non-bubbling variant (like focus/blur and the media element events): the
  // listeners/handlers on |node| fire, ancestors do not.  Used for the
  // image "load"/"error" events, which must not reach e.g. <body onload>.
  void DispatchNonBubblingToNode(dom::Node* node, std::string_view type);
  bool DispatchCancelableToNode(dom::Node* node, std::string_view type);
  bool DispatchKeyboardToNode(dom::Node* node,
                              std::string_view type,
                              std::string_view key,
                              std::string_view code);
  void DispatchEvent(dom::Element& element, std::string_view type);
  void DispatchDocumentEvent(std::string_view type);
};

} // namespace neko::javascript
