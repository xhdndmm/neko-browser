// neko::javascript DOM bindings — Node/CharacterData/NodeList family.
//
// Part of the dom_binding split (see binding/binding_internal.h): node tree
// mutation/query callbacks, the CharacterData accessors shared by Text and
// Comment, the NodeList item/length helpers, and DefineNodePrototype.

#include "neko/dom/element.h"
#include "neko/dom/node.h"

#include "binding_internal.h"

#include <quickjs.h>
#include <string>
#include <vector>

namespace neko::javascript {

JSValue NodeAppendChild(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* parent = UnwrapNode(ctx, this_val);
  if (impl == nullptr || parent == nullptr) {
    return JS_ThrowTypeError(ctx, "appendChild: detached node");
  }
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "appendChild requires one argument");
  }
  dom::Node* child = UnwrapNodeArgument(ctx, argv[0]);
  if (child == nullptr) {
    return JS_ThrowTypeError(ctx, "appendChild: argument is not a node");
  }
  return InsertNodeChecked(ctx, impl, parent, child, nullptr, "appendChild");
}

// ParentNode and ChildNode share the conversion and adoption algorithm.
JSValue NodeAppend(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return InsertVariadic(ctx, this_val, argc, argv, InsertionMethod::kAppend);
}

JSValue NodeReplaceChildren(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return InsertVariadic(ctx, this_val, argc, argv, InsertionMethod::kReplaceChildren);
}

JSValue NodePrepend(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return InsertVariadic(ctx, this_val, argc, argv, InsertionMethod::kPrepend);
}

JSValue NodeBefore(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return InsertVariadic(ctx, this_val, argc, argv, InsertionMethod::kBefore);
}

JSValue NodeAfter(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return InsertVariadic(ctx, this_val, argc, argv, InsertionMethod::kAfter);
}

JSValue NodeReplaceWith(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  return InsertVariadic(ctx, this_val, argc, argv, InsertionMethod::kReplaceWith);
}

JSValue NodeInsertBefore(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* parent = UnwrapNode(ctx, this_val);
  if (impl == nullptr || parent == nullptr) {
    return JS_ThrowTypeError(ctx, "insertBefore: detached node");
  }
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "insertBefore requires a node and a reference");
  }
  dom::Node* child = UnwrapNodeArgument(ctx, argv[0]);
  if (child == nullptr) {
    return JS_ThrowTypeError(ctx, "insertBefore: argument is not a node");
  }
  dom::Node* reference = UnwrapNodeArgument(ctx, argv[1]);
  if (reference == nullptr && !JS_IsNull(argv[1]) && !JS_IsUndefined(argv[1])) {
    return JS_ThrowTypeError(ctx, "insertBefore: reference must be a node or null");
  }
  return InsertNodeChecked(ctx, impl, parent, child, reference, "insertBefore");
}

JSValue NodeRemoveChild(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* parent = UnwrapNode(ctx, this_val);
  if (impl == nullptr || parent == nullptr) {
    return JS_ThrowTypeError(ctx, "removeChild: detached node");
  }
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "removeChild requires one argument");
  }
  dom::Node* child = UnwrapNodeArgument(ctx, argv[0]);
  if (child == nullptr)
    return JS_ThrowTypeError(ctx, "removeChild: argument is not a node");
  if (child->parent() != parent) {
    return ThrowDomException(
        ctx, "NotFoundError", "removeChild: argument is not a child of this node");
  }
  impl->TakeOwnership(child, impl->DetachChild(*child));
  impl->MarkDomDirty(parent);
  return impl->WrapNode(child);
}

JSValue
NodeHasChildNodes(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "hasChildNodes: detached node");
  }
  return JS_NewBool(ctx, node->child_count() > 0);
}

JSValue NodeCloneNode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "cloneNode: detached node");
  }
  const int deep = argc >= 1 ? JS_ToBool(ctx, argv[0]) : 0;
  if (deep < 0) {
    return JS_EXCEPTION; // pending exception from JS_ToBool
  }
  std::unique_ptr<dom::Node> clone = CloneNodeImpl(*node, deep != 0);
  if (clone == nullptr) {
    return JS_ThrowTypeError(ctx, "cloneNode: this node type cannot be cloned");
  }
  dom::Node* raw = clone.get();
  impl->created[raw] = std::move(clone);
  return impl->WrapNode(raw);
}

JSValue NodeAddEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "addEventListener: requires a node");
  }
  if (argc < 2 || IsNullishListener(argv[1])) {
    return JS_UNDEFINED;
  }
  if (!IsEventListener(ctx, argv[1])) {
    return JS_ThrowTypeError(ctx, "addEventListener: the listener is not callable");
  }
  bool ok = false;
  const std::string type = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  // Options: a boolean (capture) or an object with capture/once.
  bool capture = false;
  bool once = false;
  if (argc >= 3 && !JS_IsUndefined(argv[2])) {
    if (JS_IsBool(argv[2])) {
      const int v = JS_ToBool(ctx, argv[2]);
      if (v < 0) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_EXCEPTION;
      }
      capture = v != 0;
    } else if (JS_IsObject(argv[2])) {
      JSValue c = JS_GetPropertyStr(ctx, argv[2], "capture");
      if (JS_IsBool(c)) {
        const int v = JS_ToBool(ctx, c);
        if (v < 0) {
          JS_FreeValue(ctx, c);
          JS_FreeValue(ctx, JS_GetException(ctx));
          return JS_EXCEPTION;
        }
        capture = v != 0;
      }
      JS_FreeValue(ctx, c);
      JSValue o = JS_GetPropertyStr(ctx, argv[2], "once");
      if (JS_IsBool(o)) {
        const int v = JS_ToBool(ctx, o);
        if (v < 0) {
          JS_FreeValue(ctx, o);
          JS_FreeValue(ctx, JS_GetException(ctx));
          return JS_EXCEPTION;
        }
        once = v != 0;
      }
      JS_FreeValue(ctx, o);
    }
  }
  Impl::Listener listener;
  listener.callback = JS_DupValue(ctx, argv[1]);
  listener.capture = capture;
  listener.once = once;
  impl->listeners[node][type].push_back(std::move(listener));
  return JS_UNDEFINED;
}

JSValue NodeRemoveEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "removeEventListener: requires a node");
  }
  if (argc < 2) {
    return JS_UNDEFINED;
  }
  bool ok = false;
  const std::string type = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  // Removal matches the callback plus the capture flag (like browsers).
  bool capture = false;
  if (argc >= 3 && !JS_IsUndefined(argv[2])) {
    if (JS_IsBool(argv[2])) {
      const int v = JS_ToBool(ctx, argv[2]);
      if (v < 0) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_EXCEPTION;
      }
      capture = v != 0;
    } else if (JS_IsObject(argv[2])) {
      JSValue c = JS_GetPropertyStr(ctx, argv[2], "capture");
      if (JS_IsBool(c)) {
        const int v = JS_ToBool(ctx, c);
        if (v < 0) {
          JS_FreeValue(ctx, c);
          JS_FreeValue(ctx, JS_GetException(ctx));
          return JS_EXCEPTION;
        }
        capture = v != 0;
      }
      JS_FreeValue(ctx, c);
    }
  }
  const auto el_it = impl->listeners.find(node);
  if (el_it == impl->listeners.end()) {
    return JS_UNDEFINED;
  }
  auto type_it = el_it->second.find(type);
  if (type_it == el_it->second.end()) {
    return JS_UNDEFINED;
  }
  std::vector<Impl::Listener>& listeners = type_it->second;
  for (auto it = listeners.begin(); it != listeners.end(); ++it) {
    if (it->capture == capture && JS_IsStrictEqual(ctx, it->callback, argv[1])) {
      JS_FreeValue(ctx, it->callback);
      listeners.erase(it);
      break;
    }
  }
  if (listeners.empty()) {
    el_it->second.erase(type_it);
  }
  return JS_UNDEFINED;
}

JSValue NodeDispatchEvent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "dispatchEvent: requires a node");
  }
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return JS_ThrowTypeError(ctx, "dispatchEvent requires an event object");
  }
  // The caller may pass a real Event object (new Event(...)) or a plain
  // {type: ...} object (legacy shortcut).  Plain objects are dispatched as a
  // non-bubbling, non-cancelable event; real events keep their options.
  JSValue event = JS_UNDEFINED;
  if (IsEvent(argv[0])) {
    event = JS_DupValue(ctx, argv[0]);
  } else {
    std::string type;
    if (!EventTypeOf(ctx, argv[0], &type)) {
      return JS_EXCEPTION;
    }
    event = impl->MakeEvent(std::move(type), /*bubbles=*/false, /*cancelable=*/false);
  }
  const bool not_canceled = impl->DispatchPropagated(node, event);
  JS_FreeValue(ctx, event);
  return JS_NewBool(ctx, not_canceled);
}

JSValue NodeGetNodeType(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return JS_NewInt32(ctx, NodeTypeNumber(node->node_type()));
}

JSValue NodeGetNodeName(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  const std::string name = NodeNameOf(*node);
  return JS_NewStringLen(ctx, name.data(), name.size());
}

JSValue NodeGetTextContent(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  const std::string text = node->TextContent();
  return JS_NewStringLen(ctx, text.data(), text.size());
}

JSValue NodeSetTextContent(JSContext* ctx, JSValueConst this_val, JSValueConst value)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  if (node->NodeValue() != nullptr) {
    return CharacterDataSetData(ctx, this_val, value);
  }
  if (node->node_type() == dom::NodeType::kDocument ||
      node->node_type() == dom::NodeType::kDocumentType)
    return JS_UNDEFINED;
  bool ok = true;
  const std::string text = JS_IsNull(value) ? std::string() : ArgString(ctx, value, &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  return InsertFreshContent(
      *impl, node, text.empty() ? nullptr : std::make_unique<dom::Text>(text), nullptr, true);
}

JSValue NodeGetNodeValue(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  const std::string* value = node->NodeValue();
  if (value == nullptr) {
    return JS_NULL;
  }
  return JS_NewStringLen(ctx, value->data(), value->size());
}

JSValue NodeSetNodeValue(JSContext* ctx, JSValueConst this_val, JSValueConst value)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return node->NodeValue() == nullptr ? JS_UNDEFINED : CharacterDataSetData(ctx, this_val, value);
}

// CharacterData.data getter/setter (DOM spec §4.7): only Text and Comment
// carry data; on other nodes the accessor is absent, so these are only wired
// to the text and comment prototypes.
JSValue CharacterDataGetData(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  const std::string* value = node->NodeValue();
  if (value == nullptr) {
    return JS_UNDEFINED;
  }
  return JS_NewStringLen(ctx, value->data(), value->size());
}

JSValue CharacterDataSetData(JSContext* ctx, JSValueConst this_val, JSValueConst value)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  bool ok = true;
  const std::string text = JS_IsNull(value) ? std::string() : ArgString(ctx, value, &ok);
  if (!ok)
    return JS_EXCEPTION;
  ImplFor(ctx, this_val)->RecordCharacterDataMutation(node);
  if (node->node_type() == dom::NodeType::kText) {
    static_cast<dom::Text*>(node)->SetData(text);
  } else if (node->node_type() == dom::NodeType::kComment) {
    static_cast<dom::Comment*>(node)->SetData(text);
  }
  ImplFor(ctx, this_val)->MarkDomDirty(node);
  return JS_UNDEFINED;
}

// DocumentType.name / .publicId / .systemId (DOM §4.3.1): the three
// identifiers the HTML parser captured from the DOCTYPE.
JSValue DocumentTypeGetName(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr || node->node_type() != dom::NodeType::kDocumentType) {
    return JS_ThrowTypeError(ctx, "not a DocumentType node");
  }
  const auto* doctype = static_cast<const dom::DocumentType*>(node);
  return JS_NewStringLen(ctx, doctype->name().data(), doctype->name().size());
}

JSValue DocumentTypeGetPublicId(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr || node->node_type() != dom::NodeType::kDocumentType) {
    return JS_ThrowTypeError(ctx, "not a DocumentType node");
  }
  const auto* doctype = static_cast<const dom::DocumentType*>(node);
  return JS_NewStringLen(ctx, doctype->public_id().data(), doctype->public_id().size());
}

JSValue DocumentTypeGetSystemId(JSContext* ctx, JSValueConst this_val)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr || node->node_type() != dom::NodeType::kDocumentType) {
    return JS_ThrowTypeError(ctx, "not a DocumentType node");
  }
  const auto* doctype = static_cast<const dom::DocumentType*>(node);
  return JS_NewStringLen(ctx, doctype->system_id().data(), doctype->system_id().size());
}

JSValue NodeGetParentNode(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return impl->WrapNode(node->parent());
}

JSValue NodeGetFirstChild(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return impl->WrapNode(node->first_child());
}

JSValue NodeGetLastChild(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return impl->WrapNode(node->last_child());
}

JSValue NodeGetChildNodes(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  // Live: the returned NodeList re-queries |node|'s children on every JS DOM
  // mutation (spec: childNodes is live).
  return impl->MakeLiveCollection(node, Impl::LiveKind::kChildNodes, "");
}

JSValue NodeGetBaseURI(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  if (impl == nullptr || UnwrapNode(ctx, this_val) == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  const std::string& url = impl->document_url;
  return JS_NewStringLen(ctx, url.data(), url.size());
}

// Returns the sibling at |offset| (+1 next, -1 previous), or nullptr.
dom::Node* SiblingOf(dom::Node* node, int offset)
{
  if (node == nullptr || node->parent() == nullptr)
    return nullptr;
  dom::Node* parent = node->parent();
  for (std::size_t i = 0; i < parent->child_count(); ++i) {
    if (parent->child_at(i) == node) {
      const auto target = static_cast<std::ptrdiff_t>(i) + offset;
      return target < 0 ? nullptr : parent->child_at(static_cast<std::size_t>(target));
    }
  }
  return nullptr;
}

JSValue NodeGetNextSibling(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return impl->WrapNode(SiblingOf(node, +1));
}

JSValue NodeGetPreviousSibling(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return impl->WrapNode(SiblingOf(node, -1));
}

JSValue NodeGetParentElement(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  return impl->WrapNode(AsElement(node->parent()));
}

JSValue NodeGetOwnerDocument(JSContext* ctx, JSValueConst this_val)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "detached node");
  }
  // Per spec, Document.ownerDocument is null.
  if (node->node_type() == dom::NodeType::kDocument) {
    return JS_NULL;
  }
  dom::Node* root = RangeRootNode(node);
  return impl->WrapNode(root->node_type() == dom::NodeType::kDocument ? root : &impl->document);
}

JSValue NodeGetIsConnected(JSContext* ctx, JSValueConst this_val)
{
  auto* node = UnwrapNodeArgument(ctx, this_val);
  if (!node)
    return JS_ThrowTypeError(ctx, "isConnected requires a node");
  return JS_NewBool(ctx, RangeRootNode(node)->node_type() == dom::NodeType::kDocument);
}

JSValue NodeGetRootNode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  auto* impl = ImplFor(ctx, this_val);
  auto* node = UnwrapNodeArgument(ctx, this_val);
  if (!impl || !node)
    return JS_ThrowTypeError(ctx, "getRootNode requires a node");
  if (argc && !JS_IsNull(argv[0]) && !JS_IsUndefined(argv[0])) {
    if (!JS_IsObject(argv[0]))
      return JS_ThrowTypeError(ctx, "getRootNode options must be a dictionary");
    // Web IDL converts the dictionary first. Its getter can move the node.
    JSValue composed = JS_GetPropertyStr(ctx, argv[0], "composed");
    if (JS_IsException(composed))
      return JS_EXCEPTION;
    JS_FreeValue(ctx, composed);
  }
  // Without shadow roots the composed and ordinary roots coincide. A
  // template's content is an ordinary fragment even for composed traversal.
  return impl->WrapNode(RangeRootNode(node));
}

namespace {

JSValue CompareNodes(JSContext* ctx, JSValueConst receiver, int argc, JSValueConst* argv, bool deep)
{
  auto* node = UnwrapNodeArgument(ctx, receiver);
  if (!node || argc < 1)
    return JS_ThrowTypeError(ctx, "node comparison needs a node and an argument");
  if (JS_IsNull(argv[0]) || JS_IsUndefined(argv[0]))
    return JS_FALSE;
  auto* other = UnwrapNodeArgument(ctx, argv[0]);
  if (!other)
    return JS_ThrowTypeError(ctx, "expected a node or null");
  return JS_NewBool(ctx, deep ? node->IsEqualNode(*other) : node == other);
}

enum Position : int
{
  kDisconnected = 1,
  kPreceding = 2,
  kFollowing = 4,
  kContains = 8,
  kContainedBy = 16,
  kImplementationSpecific = 32
};

} // namespace

JSValue NodeIsSameNode(JSContext* ctx, JSValueConst receiver, int argc, JSValueConst* argv)
{
  return CompareNodes(ctx, receiver, argc, argv, false);
}

JSValue NodeIsEqualNode(JSContext* ctx, JSValueConst receiver, int argc, JSValueConst* argv)
{
  return CompareNodes(ctx, receiver, argc, argv, true);
}

JSValue
NodeCompareDocumentPosition(JSContext* ctx, JSValueConst receiver, int argc, JSValueConst* argv)
{
  auto* impl = ImplFor(ctx, receiver);
  auto* a = UnwrapNodeArgument(ctx, receiver);
  auto* b = argc > 0 ? UnwrapNodeArgument(ctx, argv[0]) : nullptr;
  if (!impl || !a || !b)
    return JS_ThrowTypeError(ctx, "compareDocumentPosition requires nodes");
  if (a == b)
    return JS_NewInt32(ctx, 0);
  auto* left = RangeRootNode(a);
  auto* right = RangeRootNode(b);
  if (left != right) {
    auto& order = impl->root_order;
    const auto first = order.try_emplace(left, order.size()).first->second;
    const auto second = order.try_emplace(right, order.size()).first->second;
    return JS_NewInt32(
        ctx, kDisconnected | kImplementationSpecific | (first < second ? kFollowing : kPreceding));
  }
  if (IsAncestorOf(a, b))
    return JS_NewInt32(ctx, kFollowing | kContainedBy);
  if (IsAncestorOf(b, a))
    return JS_NewInt32(ctx, kPreceding | kContains);
  return JS_NewInt32(ctx, CompareRangeBoundaryPoints(a, 0, b, 0) < 0 ? kFollowing : kPreceding);
}

JSValue NodeContains(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (node == nullptr) {
    return JS_ThrowTypeError(ctx, "contains: detached node");
  }
  if (argc < 1) {
    return JS_NewBool(ctx, false);
  }
  dom::Node* other = UnwrapNode(ctx, argv[0]);
  if (other == nullptr) {
    return JS_NewBool(ctx, false);
  }
  if (other == node) {
    return JS_NewBool(ctx, true);
  }
  return JS_NewBool(ctx, IsAncestorOf(node, other));
}

JSValue NodeReplaceChild(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* parent = UnwrapNode(ctx, this_val);
  if (impl == nullptr || parent == nullptr) {
    return JS_ThrowTypeError(ctx, "replaceChild: detached node");
  }
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "replaceChild requires (newChild, oldChild)");
  }
  dom::Node* new_child = UnwrapNodeArgument(ctx, argv[0]);
  dom::Node* old_child = UnwrapNodeArgument(ctx, argv[1]);
  if (new_child == nullptr || old_child == nullptr) {
    return JS_ThrowTypeError(ctx, "replaceChild: arguments are not nodes");
  }
  return InsertNodeChecked(
      ctx, impl, parent, new_child, SiblingOf(old_child, 1), "replaceChild", old_child);
}

JSValue NodeNormalize(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/)
{
  Impl* impl = ImplFor(ctx, this_val);
  dom::Node* node = UnwrapNode(ctx, this_val);
  if (impl == nullptr || node == nullptr) {
    return JS_ThrowTypeError(ctx, "normalize: detached node");
  }
  // Snapshot the children: merging calls RemoveChild, which mutates the
  // children vector, and range-iterating a view over it while erasing would
  // invalidate the end iterator (out-of-bounds dereference).
  std::vector<dom::Node*> children;
  children.reserve(node->child_count());
  for (dom::Node* child : node->ChildNodes()) {
    children.push_back(child);
  }
  // Merge adjacent Text nodes (DOM spec: normalize()).
  for (dom::Node* child : children) {
    if (child->node_type() != dom::NodeType::kText) {
      continue;
    }
    while (true) {
      dom::Node* next = SiblingOf(child, +1);
      if (next == nullptr || next->node_type() != dom::NodeType::kText) {
        break;
      }
      auto* text = static_cast<dom::Text*>(child);
      auto* next_text = static_cast<dom::Text*>(next);
      text->AppendData(next_text->data());
      std::unique_ptr<dom::Node> removed = node->RemoveChild(next);
      impl->TakeOwnership(next, std::move(removed));
    }
  }
  // Recurse into element children (normalize() applies to the whole subtree).
  for (dom::Node* child : children) {
    if (child->node_type() == dom::NodeType::kElement) {
      JSValue child_wrap = impl->WrapNode(child);
      JSValue result = NodeNormalize(ctx, child_wrap, 0, nullptr);
      JS_FreeValue(ctx, child_wrap);
      if (JS_IsException(result)) {
        return result;
      }
      JS_FreeValue(ctx, result);
    }
  }
  return JS_UNDEFINED;
}

// ---------------------------------------------------------------------------
// Element methods and accessors.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Prototype construction.
// ---------------------------------------------------------------------------

#include "generated/node_binding_generated.inc"

void DefineNodePrototype(JSContext* ctx, Impl& impl)
{
  DefineGeneratedNodeBindingNodeProto(ctx, impl);
  static constexpr std::pair<const char*, int> constants[] = {
      {"ELEMENT_NODE", 1},
      {"ATTRIBUTE_NODE", 2},
      {"TEXT_NODE", 3},
      {"CDATA_SECTION_NODE", 4},
      {"ENTITY_REFERENCE_NODE", 5},
      {"ENTITY_NODE", 6},
      {"PROCESSING_INSTRUCTION_NODE", 7},
      {"COMMENT_NODE", 8},
      {"DOCUMENT_NODE", 9},
      {"DOCUMENT_TYPE_NODE", 10},
      {"DOCUMENT_FRAGMENT_NODE", 11},
      {"NOTATION_NODE", 12},
      {"DOCUMENT_POSITION_DISCONNECTED", kDisconnected},
      {"DOCUMENT_POSITION_PRECEDING", kPreceding},
      {"DOCUMENT_POSITION_FOLLOWING", kFollowing},
      {"DOCUMENT_POSITION_CONTAINS", kContains},
      {"DOCUMENT_POSITION_CONTAINED_BY", kContainedBy},
      {"DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC", kImplementationSpecific}};
  JSValue ctor = JS_GetPropertyStr(ctx, impl.node_proto, "constructor");
  for (const auto& [name, value] : constants) {
    JS_DefinePropertyValueStr(ctx, ctor, name, JS_NewInt32(ctx, value), JS_PROP_ENUMERABLE);
    JS_DefinePropertyValueStr(
        ctx, impl.node_proto, name, JS_NewInt32(ctx, value), JS_PROP_ENUMERABLE);
  }
  JS_FreeValue(ctx, ctor);
}

JSValue NodeListItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  if (argc < 1) {
    return JS_NULL;
  }
  int32_t index = -1;
  (void)JS_ToInt32(ctx, &index, argv[0]);
  if (index < 0) {
    return JS_NULL;
  }
  return JS_GetPropertyUint32(ctx, this_val, static_cast<uint32_t>(index));
}

JSValue NodeListLength(JSContext* ctx, JSValueConst this_val)
{
  JSValue value = JS_GetPropertyStr(ctx, this_val, "length");
  return value;
}

JSValue HTMLCollectionNamedItem(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  if (argc < 1) {
    return JS_NULL;
  }
  bool ok = false;
  const std::string name = ArgString(ctx, argv[0], &ok);
  if (!ok) {
    return JS_EXCEPTION;
  }
  JSValue length_value = JS_GetPropertyStr(ctx, this_val, "length");
  uint32_t length = 0;
  (void)JS_ToUint32(ctx, &length, length_value);
  JS_FreeValue(ctx, length_value);
  for (uint32_t index = 0; index < length; ++index) {
    JSValue value = JS_GetPropertyUint32(ctx, this_val, index);
    dom::Element* element = AsElement(UnwrapNode(ctx, value));
    if (element != nullptr) {
      const auto id = element->Id();
      const auto element_name = element->GetAttribute("name");
      if ((id.has_value() && *id == name) || (element_name.has_value() && *element_name == name)) {
        return value;
      }
    }
    JS_FreeValue(ctx, value);
  }
  return JS_NULL;
}

} // namespace neko::javascript
