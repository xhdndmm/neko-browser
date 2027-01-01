#include "neko/dom/node.h"

#include "neko/dom/element.h"

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

namespace neko::dom {
namespace {

const Node* ParentOrHost(const Node& node)
{
  if (node.node_type() == NodeType::kDocumentFragment) {
    return static_cast<const DocumentFragment&>(node).host();
  }
  return node.parent();
}

// Escapes text content for serialization.
std::string EscapeText(std::string_view text)
{
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
    case '&':
      out += "&amp;";
      break;
    case '<':
      out += "&lt;";
      break;
    case '>':
      out += "&gt;";
      break;
    default:
      out.push_back(c);
      break;
    }
  }
  return out;
}

void FindFirstTitle(const Node* node, const Element** out)
{
  if (*out != nullptr) {
    return;
  }
  for (Node* child : node->ChildNodes()) {
    if (child->node_type() != NodeType::kElement) {
      continue;
    }
    const Element* element = static_cast<const Element*>(child);
    if (element->tag_name() == "title") {
      *out = element;
      return;
    }
    FindFirstTitle(element, out);
  }
}

} // namespace

Node::~Node() = default;

Node::Node(NodeType type) : node_type_(type) {}

Node* Node::first_child() const
{
  return children_.empty() ? nullptr : children_.front().get();
}

Node* Node::last_child() const
{
  return children_.empty() ? nullptr : children_.back().get();
}

Node* Node::child_at(std::size_t index) const
{
  return index < children_.size() ? children_[index].get() : nullptr;
}

bool Node::IsHostIncludingInclusiveAncestorOf(const Node& node) const
{
  for (const Node* ancestor = &node; ancestor != nullptr; ancestor = ParentOrHost(*ancestor)) {
    if (ancestor == this) {
      return true;
    }
  }
  return false;
}

bool Node::CanAcceptChild(const Node& child) const
{
  return child.parent() == nullptr && !child.IsHostIncludingInclusiveAncestorOf(*this) &&
         !WouldExceedMaximumTreeDepth(child);
}

bool Node::WouldExceedMaximumTreeDepth(const Node& child) const
{
  // Template contents share the host's level. A fragment being inserted
  // contributes its children only, so it does not consume an extra level.
  std::size_t insertion_depth = child.node_type() == NodeType::kDocumentFragment ? 0 : 1;
  for (const Node* ancestor = this; ancestor != nullptr; ancestor = ParentOrHost(*ancestor)) {
    if (ancestor->parent() != nullptr) {
      ++insertion_depth;
    }
  }

  std::vector<std::pair<const Node*, std::size_t>> pending;
  pending.push_back({&child, insertion_depth});
  while (!pending.empty()) {
    const auto [node, depth] = pending.back();
    pending.pop_back();
    if (depth > kMaximumTreeDepth) {
      return true;
    }
    if (node->node_type() == NodeType::kElement) {
      if (const auto* host = static_cast<const Element*>(node)->AsTemplate()) {
        pending.push_back({host->content(), depth});
      }
    }
    for (const std::unique_ptr<Node>& descendant : node->children_) {
      pending.push_back({descendant.get(), depth + 1});
    }
  }
  return false;
}

bool Node::AppendChild(std::unique_ptr<Node> child)
{
  // The DOM "insert" algorithm (dom.spec.whatwg.org §4.2.3): inserting a
  // DocumentFragment inserts its children instead of the fragment itself.
  if (child == nullptr || !CanAcceptChild(*child)) {
    return false;
  }
  if (child->node_type() == NodeType::kDocumentFragment) {
    while (child->first_child() != nullptr) {
      Node* c = child->first_child();
      std::unique_ptr<Node> detached = child->RemoveChild(c);
      if (!AppendChild(std::move(detached))) {
        return false;
      }
    }
    return true;
  }
  child->SetParent(this);
  children_.push_back(std::move(child));
  return true;
}

bool Node::InsertBefore(std::unique_ptr<Node> child, Node* reference)
{
  if (child == nullptr || !CanAcceptChild(*child)) {
    return false;
  }
  if (child->node_type() == NodeType::kDocumentFragment) {
    while (child->first_child() != nullptr) {
      Node* c = child->first_child();
      std::unique_ptr<Node> detached = child->RemoveChild(c);
      if (!InsertBefore(std::move(detached), reference)) {
        return false;
      }
    }
    return true;
  }
  const auto it =
      std::find_if(children_.begin(), children_.end(), [&](const std::unique_ptr<Node>& c) {
        return c.get() == reference;
      });
  if (it == children_.end()) {
    if (reference != nullptr) {
      return false;
    }
    child->SetParent(this);
    children_.push_back(std::move(child));
    return true;
  }
  child->SetParent(this);
  children_.insert(it, std::move(child));
  return true;
}

std::unique_ptr<Node> Node::RemoveChild(Node* child)
{
  for (auto it = children_.begin(); it != children_.end(); ++it) {
    if (it->get() == child) {
      std::unique_ptr<Node> removed = std::move(*it);
      children_.erase(it);
      removed->SetParent(nullptr);
      return removed;
    }
  }
  return nullptr;
}

bool Node::IsEqualNode(const Node& other) const
{
  if (this == &other)
    return true;
  if (node_type_ != other.node_type_ || node_name() != other.node_name() ||
      child_count() != other.child_count())
    return false;

  if (node_type_ == NodeType::kElement) {
    const auto& a = static_cast<const Element&>(*this);
    const auto& b = static_cast<const Element&>(other);
    if (a.namespace_uri() != b.namespace_uri() || a.attributes().size() != b.attributes().size())
      return false;
    std::unordered_map<std::string_view, std::string_view> values;
    for (const auto& attr : a.attributes())
      values.emplace(attr.name, attr.value);
    for (const auto& attr : b.attributes()) {
      const auto match = values.find(attr.name);
      if (match == values.end() || match->second != attr.value)
        return false;
    }
  } else if (node_type_ == NodeType::kDocumentType) {
    const auto& a = static_cast<const DocumentType&>(*this);
    const auto& b = static_cast<const DocumentType&>(other);
    if (a.public_id() != b.public_id() || a.system_id() != b.system_id())
      return false;
  } else if (const auto* data = NodeValue()) {
    if (!other.NodeValue() || *data != *other.NodeValue())
      return false;
  }
  for (std::size_t i = 0; i < child_count(); ++i) {
    if (!child_at(i)->IsEqualNode(*other.child_at(i)))
      return false;
  }
  return true;
}

std::string Node::TextContent() const
{
  std::string out;
  for (Node* child : ChildNodes()) {
    out += child->TextContent();
  }
  return out;
}

const std::string* Node::NodeValue() const
{
  return nullptr;
}

std::string Node::ToString() const
{
  std::string out;
  for (Node* child : ChildNodes()) {
    out += child->ToString();
  }
  return out;
}

// ---- Leaf nodes -------------------------------------------------------------

Text::Text(std::string data) : Node(NodeType::kText), data_(std::move(data)) {}

std::string Text::ToString() const
{
  return EscapeText(data_);
}

Comment::Comment(std::string data) : Node(NodeType::kComment), data_(std::move(data)) {}

std::string Comment::ToString() const
{
  return "<!--" + data_ + "-->";
}

DocumentType::DocumentType(std::string name, std::string public_id, std::string system_id)
    : Node(NodeType::kDocumentType), name_(std::move(name)), public_id_(std::move(public_id)),
      system_id_(std::move(system_id))
{}

std::string DocumentType::ToString() const
{
  std::string out = "<!DOCTYPE " + name_;
  if (!public_id_.empty()) {
    out += " PUBLIC \"" + public_id_ + "\"";
    if (!system_id_.empty()) {
      out += " \"" + system_id_ + "\"";
    }
  } else if (!system_id_.empty()) {
    out += " SYSTEM \"" + system_id_ + "\"";
  }
  out += ">";
  return out;
}

DocumentFragment::DocumentFragment() : Node(NodeType::kDocumentFragment) {}

Document::Document() : Node(NodeType::kDocument) {}

Element* Document::document_element() const
{
  for (Node* child : ChildNodes()) {
    if (child->node_type() == NodeType::kElement) {
      return static_cast<Element*>(child);
    }
  }
  return nullptr;
}

std::string Document::Title() const
{
  const Element* title = nullptr;
  FindFirstTitle(this, &title);
  return title != nullptr ? title->TextContent() : std::string();
}

std::string Document::Language() const
{
  const Element* root = document_element();
  if (root == nullptr) {
    return {};
  }
  const std::optional<std::string_view> lang = root->GetAttribute("lang");
  if (lang.has_value() && !lang->empty()) {
    return std::string(*lang);
  }
  return {};
}

std::string Document::ToString() const
{
  return Node::ToString();
}

} // namespace neko::dom
