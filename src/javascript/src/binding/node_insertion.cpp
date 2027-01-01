// DOM §4.2.3, §4.2.6 and §4.2.8. Convert all Web IDL arguments before
// inspecting the tree. Validate the final placement before transferring any
// ownership. Only refresh live JS collections and run scripts after the move.
#include "neko/dom/element.h"

#include "binding_internal.h"

#include <algorithm>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neko::javascript {
namespace {

using dom::Node;
using dom::NodeType;

struct Insertion
{
  Node* parent;
  Node* reference;
  Node* replaced;
  bool replace_all;
  std::vector<Node*> nodes;
  std::unordered_set<Node*> moving;
  std::unordered_set<Node*> fragments;

  Insertion(Node* destination, Node* before, Node* replace = nullptr, bool all = false)
      : parent(destination), reference(before), replaced(replace), replace_all(all)
  {}

  // A repeated node moves to its last position. Expanding a fragment consumes
  // its remaining children once, even when a child is also a direct argument.
  void Expand(const std::vector<Node*>& arguments)
  {
    bool repeated = false;
    for (Node* arg : arguments) {
      if (arg->node_type() == NodeType::kDocumentFragment) {
        if (fragments.insert(arg).second) {
          for (Node* child : arg->ChildNodes()) {
            if (moving.insert(child).second)
              nodes.push_back(child);
          }
        }
      } else {
        repeated |= !moving.insert(arg).second;
        nodes.push_back(arg);
      }
    }
    if (repeated) {
      std::unordered_set<Node*> seen;
      auto out = nodes.rbegin();
      for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
        if (seen.insert(*it).second)
          *out++ = *it;
      }
      nodes.erase(nodes.begin(), out.base());
    }

    // Keep the first viable anchor after the nodes that will move, including
    // insertBefore(node, node) and replaceWith(..., this, ...).
    if (moving.contains(reference)) {
      bool found = false;
      for (Node* child : parent->ChildNodes()) {
        found |= child == reference;
        if (found && !moving.contains(child)) {
          reference = child;
          return;
        }
      }
      reference = nullptr;
    }
  }

  bool ValidDocumentOrder() const
  {
    bool element = false;
    bool doctype = false;
    const auto accept = [&](Node* node) {
      switch (node->node_type()) {
      case NodeType::kComment:
        return true;
      case NodeType::kElement:
        return !std::exchange(element, true);
      case NodeType::kDocumentType:
        return !element && !std::exchange(doctype, true);
      default:
        return false;
      }
    };
    const auto insert = [&]() { return std::all_of(nodes.begin(), nodes.end(), accept); };
    if (!replace_all) {
      for (Node* existing : parent->ChildNodes()) {
        if (existing == reference && !insert())
          return false;
        if (existing != replaced && !moving.contains(existing) && !accept(existing))
          return false;
      }
    }
    return reference != nullptr || insert();
  }

  bool Validate(JSContext* ctx, const std::vector<Node*>& arguments, std::string_view operation)
  {
    const auto reject = [&](std::string_view name, std::string_view why) {
      ThrowDomException(ctx, name, std::string(operation) + ": " + std::string(why));
      return false;
    };
    const bool document = parent->node_type() == NodeType::kDocument;
    if (!document && parent->node_type() != NodeType::kElement &&
        parent->node_type() != NodeType::kDocumentFragment) {
      return reject("HierarchyRequestError", "this node cannot have children");
    }
    if ((reference && reference->parent() != parent) ||
        (replaced && replaced->parent() != parent)) {
      return reject("NotFoundError", "not a child of this parent");
    }
    for (const Node* node : arguments) {
      if (node->IsHostIncludingInclusiveAncestorOf(*parent))
        return reject("HierarchyRequestError", "cannot insert an ancestor");
    }
    Expand(arguments);
    for (const Node* node : nodes) {
      if (node->node_type() == NodeType::kDocument ||
          (node->node_type() == NodeType::kDocumentType && !document))
        return reject("HierarchyRequestError", "invalid child type");
      if (parent->WouldExceedMaximumTreeDepth(*node))
        return reject("HierarchyRequestError", "maximum tree depth exceeded");
    }
    if (document && !ValidDocumentOrder())
      return reject("HierarchyRequestError", "invalid document children");
    return true;
  }
};

using NewNodes = std::unordered_map<Node*, std::unique_ptr<Node>>;

// Temporarily own detached inputs. All JS-visible nodes must either be in a
// tree or be owned by the binder again before returning to JavaScript.
JSValue Apply(Impl& impl, const Insertion& plan, NewNodes& fresh)
{
  std::vector<std::unique_ptr<Node>> staged(plan.nodes.size());
  for (std::size_t i = 0; i < plan.nodes.size(); ++i) {
    Node* node = plan.nodes[i];
    if (node->parent())
      continue;
    auto text = fresh.find(node);
    staged[i] = text != fresh.end() ? std::move(text->second) : impl.ReleaseOwned(node);
    if (!staged[i]) {
      for (std::size_t j = 0; j < i; ++j) {
        if (staged[j] && !fresh.contains(plan.nodes[j]))
          impl.TakeOwnership(plan.nodes[j], std::move(staged[j]));
      }
      return JS_ThrowTypeError(impl.ctx, "cannot adopt an unowned node");
    }
  }

  // A fragment retains its original owner (including a template host). Its
  // children alone move, with one removal record on the fragment.
  std::unordered_set<Node*> changed;
  for (Node* fragment : plan.fragments) {
    if (!fresh.contains(fragment) && fragment->first_child() && !impl.mutation_observers.empty()) {
      std::vector<Node*> children;
      for (Node* node : fragment->ChildNodes())
        children.push_back(node);
      impl.RecordChildListMutation(fragment, {}, std::move(children));
    }
  }
  for (std::size_t i = 0; i < plan.nodes.size(); ++i) {
    Node* node = plan.nodes[i];
    if (Node* source = node->parent()) {
      staged[i] =
          plan.fragments.contains(source) ? source->RemoveChild(node) : impl.DetachChild(*node);
      if (!fresh.contains(source))
        changed.insert(source);
    }
  }

  Node* parent = plan.parent;
  std::vector<Node*> removed;
  const auto remove = [&](Node* child) {
    removed.push_back(child);
    impl.TakeOwnership(child, parent->RemoveChild(child));
  };
  if (plan.replace_all) {
    while (parent->first_child())
      remove(parent->first_child());
  } else if (plan.replaced && plan.replaced->parent() == parent) {
    remove(plan.replaced);
  }

  Node* previous = !impl.mutation_observers.empty() && plan.reference
                       ? SiblingOf(plan.reference, -1)
                       : parent->last_child();
  for (auto& node : staged) {
    // The reference is outside the moving set. No script or collection
    // callback can change it during the transfer.
    if (plan.reference)
      parent->InsertBefore(std::move(node), plan.reference);
    else
      parent->AppendChild(std::move(node));
  }
  if (!plan.nodes.empty() || !removed.empty()) {
    if (!impl.mutation_observers.empty())
      impl.RecordChildListMutation(
          parent, plan.nodes, std::move(removed), previous, plan.reference);
    changed.insert(parent);
  }
  for (Node* root : changed)
    impl.MarkDomDirty(root);
  impl.PrepareConnectedScripts(plan.nodes);
  return JS_UNDEFINED;
}

} // namespace

std::unique_ptr<Node> Impl::DetachChild(Node& child)
{
  Node* parent = child.parent();
  if (!parent)
    return nullptr;
  if (!mutation_observers.empty()) {
    RecordChildListMutation(parent, {}, {&child}, SiblingOf(&child, -1), SiblingOf(&child, 1));
  }
  return parent->RemoveChild(&child);
}

JSValue InsertFreshContent(
    Impl& impl, Node* parent, std::unique_ptr<Node> node, Node* reference, bool replace_all)
{
  Insertion plan(parent, reference, nullptr, replace_all);
  std::vector<Node*> arguments;
  if (node)
    arguments.push_back(node.get());
  if (!plan.Validate(impl.ctx, arguments, "content insertion"))
    return JS_EXCEPTION;
  NewNodes fresh;
  if (node) {
    if (node->node_type() == NodeType::kDocumentFragment)
      impl.MarkScriptsAlreadyStarted(*node);
    fresh.emplace(arguments.front(), std::move(node));
  }
  return Apply(impl, plan, fresh);
}

bool CheckPreInsertion(JSContext* ctx, Node* parent, Node* node, Node* reference)
{
  return Insertion(parent, reference).Validate(ctx, {node}, "Range.insertNode");
}

JSValue InsertNodeChecked(JSContext* ctx,
                          Impl* impl,
                          Node* parent,
                          Node* child,
                          Node* reference,
                          const char* operation,
                          Node* replaced)
{
  Insertion plan(parent, reference, replaced);
  NewNodes fresh;
  if (!plan.Validate(ctx, {child}, operation) || JS_IsException(Apply(*impl, plan, fresh)))
    return JS_EXCEPTION;
  return impl->WrapNode(replaced ? replaced : child);
}

JSValue InsertVariadic(
    JSContext* ctx, JSValueConst receiver, int argc, JSValueConst* argv, InsertionMethod method)
{
  Impl* impl = ImplFor(ctx, receiver);
  Node* target = UnwrapNodeArgument(ctx, receiver);
  if (!impl || !target)
    return JS_ThrowTypeError(ctx, "invalid Node receiver");

  std::vector<Node*> arguments;
  NewNodes fresh;
  for (int i = 0; i < argc; ++i) {
    if (Node* node = UnwrapNodeArgument(ctx, argv[i])) {
      arguments.push_back(node);
    } else {
      // Web IDL (Node or DOMString): preserve exceptions from toString(),
      // and do not resolve the parent until user code has finished.
      std::size_t size = 0;
      const char* s = JS_ToCStringLen(ctx, &size, argv[i]);
      if (!s)
        return JS_EXCEPTION;
      auto text = std::make_unique<dom::Text>(std::string(s, size));
      JS_FreeCString(ctx, s);
      arguments.push_back(text.get());
      fresh.emplace(arguments.back(), std::move(text));
    }
  }

  Node* parent = target;
  Node* before = nullptr;
  Node* replaced = nullptr;
  switch (method) {
  case InsertionMethod::kAppend:
  case InsertionMethod::kReplaceChildren:
    break;
  case InsertionMethod::kPrepend:
    before = target->first_child();
    break;
  case InsertionMethod::kBefore:
  case InsertionMethod::kAfter:
  case InsertionMethod::kReplaceWith:
    parent = target->parent();
    if (!parent)
      return JS_UNDEFINED;
    before = method == InsertionMethod::kBefore ? target : SiblingOf(target, 1);
    if (method == InsertionMethod::kReplaceWith)
      replaced = target;
    break;
  }

  Insertion plan(parent, before, replaced, method == InsertionMethod::kReplaceChildren);
  if (!plan.Validate(ctx, arguments, "DOM insertion"))
    return JS_EXCEPTION;
  return Apply(*impl, plan, fresh);
}

} // namespace neko::javascript
