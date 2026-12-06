#include "neko/dom/selector.h"

#include "neko/base/string_util.h"
#include "neko/base/utf8.h"
#include "neko/dom/query.h"

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neko::dom {
namespace {

bool IsNameStart(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool IsNameChar(char c)
{
  return IsNameStart(c) || (c >= '0' && c <= '9') || c == '-';
}

bool IsWhitespace(char c)
{
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Splits a selector list on top-level commas.
std::vector<std::string_view> SplitOnCommas(std::string_view text)
{
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  int depth = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '[' || c == '(') {
      ++depth;
    } else if (c == ']' || c == ')') {
      if (depth > 0) {
        --depth;
      }
    } else if (c == ',' && depth == 0) {
      parts.push_back(text.substr(start, i - start));
      start = i + 1;
    }
  }
  parts.push_back(text.substr(start));
  return parts;
}

// CSS Syntax §4.3.3 "consume an escaped code point": |i| sits just past the
// backslash.  \ + 1-6 hex digits (plus one optional trailing whitespace) is
// that code point; \ + anything else is the character itself.
bool IsHexDigit(char c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

std::string ConsumeEscape(std::string_view text, std::size_t& i)
{
  if (i >= text.size()) {
    return base::EncodeUtf8(0xFFFD);
  }
  if (IsHexDigit(text[i])) {
    std::string hex;
    while (i < text.size() && hex.size() < 6 && IsHexDigit(text[i])) {
      hex.push_back(text[i++]);
    }
    if (i < text.size() && IsWhitespace(text[i])) {
      ++i;
    }
    const char32_t code_point =
        hex.empty() ? 0 : static_cast<char32_t>(std::strtoul(hex.c_str(), nullptr, 16));
    return base::EncodeUtf8(code_point == 0 ? 0xFFFD : code_point);
  }
  return std::string(1, text[i++]);
}

// An ident sequence (§4.3.4) starting at |i|: name characters and escapes,
// decoded.  A backslash before a newline (or at EOF) is invalid and ends the
// name.
std::string ConsumeName(std::string_view text, std::size_t& i)
{
  std::string out;
  while (i < text.size()) {
    const char c = text[i];
    if (c == '\\') {
      if (i + 1 >= text.size() || text[i + 1] == '\n') {
        break;
      }
      ++i;
      out += ConsumeEscape(text, i);
      continue;
    }
    if (!IsNameChar(c)) {
      break;
    }
    out.push_back(c);
    ++i;
  }
  return out;
}

bool ParseCompound(std::string_view text, CompoundSelector& out);
bool CompoundMatches(const dom::Element& element,
                     const CompoundSelector& compound,
                     const MatchState* state);
// :has(<relative selector list>) -- defined after the matcher helpers below.
bool HasMatches(const dom::Element& element, std::string_view args, const MatchState* state);

// Parses a compound selector (no combinators).
bool ParseCompound(std::string_view text, CompoundSelector& out)
{
  std::size_t i = 0;
  while (i < text.size() && IsWhitespace(text[i])) {
    ++i;
  }
  while (i < text.size()) {
    while (i < text.size() && IsWhitespace(text[i])) {
      ++i;
    }
    if (i >= text.size()) {
      break;
    }
    const char c = text[i];
    if (c == '*') {
      ++i;
    } else if (c == '#') {
      std::size_t j = i + 1;
      std::string name = ConsumeName(text, j);
      if (name.empty() || out.id.has_value()) {
        return false;
      }
      out.id = std::move(name);
      i = j;
    } else if (c == '.') {
      std::size_t j = i + 1;
      std::string name = ConsumeName(text, j);
      if (name.empty()) {
        return false;
      }
      out.classes.push_back(std::move(name));
      i = j;
    } else if (c == '[') {
      // attribute selector: [name], [name op "value"]
      std::size_t j = i + 1;
      while (j < text.size() && text[j] != ']') {
        ++j;
      }
      if (j >= text.size()) {
        return false;
      }
      const std::string_view inner = text.substr(i + 1, j - i - 1);
      // parse name [op value]
      std::size_t k = 0;
      while (k < inner.size() && inner[k] != '=' && inner[k] != ' ' && inner[k] != '\t' &&
             inner[k] != '~' && inner[k] != '|' && inner[k] != '^' && inner[k] != '$' &&
             inner[k] != '*') {
        ++k;
      }
      if (k == 0) {
        return false;
      }
      AttributeSelector attr;
      attr.name = base::ToLower(inner.substr(0, k));
      std::string_view rest = inner.substr(k);
      while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest.remove_prefix(1);
      }
      if (rest.empty()) {
        attr.op = "";
      } else {
        if (rest.rfind("~=", 0) == 0) {
          attr.op = "~=";
        } else if (rest.rfind("|=", 0) == 0) {
          attr.op = "|=";
        } else if (rest.rfind("^=", 0) == 0) {
          attr.op = "^=";
        } else if (rest.rfind("$=", 0) == 0) {
          attr.op = "$=";
        } else if (rest.rfind("*=", 0) == 0) {
          attr.op = "*=";
        } else if (rest.rfind("=", 0) == 0) {
          attr.op = "=";
        } else {
          return false;
        }
        rest.remove_prefix(attr.op.size());
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
          rest.remove_prefix(1);
        }
        if (!rest.empty() && (rest.front() == '"' || rest.front() == '\'')) {
          const char quote = rest.front();
          rest.remove_prefix(1);
          const std::size_t end = rest.find(quote);
          if (end == std::string_view::npos) {
            return false;
          }
          attr.value = std::string(rest.substr(0, end));
        } else {
          attr.value = std::string(rest);
        }
      }
      out.attributes.push_back(std::move(attr));
      i = j + 1;
    } else if (c == ':') {
      std::size_t j = i + 1;
      std::string pseudo_name = ConsumeName(text, j);
      if (pseudo_name.empty()) {
        return false;
      }
      std::string pseudo = pseudo_name;
      if (j < text.size() && text[j] == '(') {
        // The argument may nest parentheses (:not(:has(ul)), :has(:not(.x))),
        // so scan to the matching close paren instead of the first one.
        std::size_t k = j + 1;
        int depth = 1;
        while (k < text.size() && depth > 0) {
          if (text[k] == '(') {
            ++depth;
          } else if (text[k] == ')') {
            --depth;
          }
          ++k;
        }
        if (depth > 0) {
          return false;
        }
        pseudo += std::string(text.substr(j, k - j));
        i = k;
      } else {
        i = j;
      }
      out.pseudo_classes.push_back(std::move(pseudo));
    } else if (IsNameStart(c) || c == '\\') {
      std::size_t j = i;
      std::string name = ConsumeName(text, j);
      if (out.tag.has_value()) {
        return false;
      }
      out.tag = base::ToLower(name);
      i = j;
    } else {
      return false;
    }
  }
  return true;
}

// Parses a complex selector: compounds separated by combinators.
bool ParseComplex(std::string_view text, ComplexSelector& out)
{
  std::size_t i = 0;
  for (;;) {
    while (i < text.size() && IsWhitespace(text[i])) {
      ++i;
    }
    if (i >= text.size()) {
      break;
    }
    const std::size_t start = i;
    int depth = 0;
    while (i < text.size()) {
      const char ch = text[i];
      if (ch == '[') {
        ++depth;
      } else if (ch == ']' && depth > 0) {
        --depth;
      } else if (ch == '(') {
        ++depth;
      } else if (ch == ')' && depth > 0) {
        --depth;
      }
      if (ch == '\\') {
        // An escape belongs to the compound being scanned: step over the
        // backslash and the escaped code point.  Its optional trailing
        // whitespace is part of the escape, not a descendant combinator.
        ++i;
        if (i < text.size() && IsHexDigit(text[i])) {
          while (i < text.size() && IsHexDigit(text[i])) {
            ++i;
          }
          if (i < text.size() && IsWhitespace(text[i])) {
            ++i;
          }
        } else if (i < text.size()) {
          ++i;
        }
        continue;
      }
      // Combinator characters only act as combinators outside brackets and
      // parentheses (e.g. the '+' inside :nth-child(2n+1)).
      if (depth == 0 && (IsWhitespace(ch) || ch == '>' || ch == '+' || ch == '~')) {
        break;
      }
      ++i;
    }
    CompoundSelector compound;
    if (!ParseCompound(text.substr(start, i - start), compound)) {
      return false;
    }
    out.compounds.push_back(std::move(compound));

    while (i < text.size() && IsWhitespace(text[i])) {
      ++i;
    }
    if (i >= text.size()) {
      break;
    }
    if (text[i] == '>') {
      out.combinators.push_back(Combinator::kChild);
      ++i;
    } else if (text[i] == '+') {
      out.combinators.push_back(Combinator::kNextSibling);
      ++i;
    } else if (text[i] == '~') {
      out.combinators.push_back(Combinator::kSubsequentSibling);
      ++i;
    } else {
      out.combinators.push_back(Combinator::kDescendant);
    }
  }
  return !out.compounds.empty() && out.combinators.size() == out.compounds.size() - 1;
}

const dom::Element* PreviousElementSibling(const dom::Node* node)
{
  // Walk the parent's children, remembering the last element seen before
  // |node|.
  const dom::Node* parent = node->parent();
  if (parent == nullptr) {
    return nullptr;
  }
  const dom::Element* prev = nullptr;
  for (dom::Node* child : parent->ChildNodes()) {
    if (child == node) {
      return prev;
    }
    if (child->node_type() == dom::NodeType::kElement) {
      prev = static_cast<const dom::Element*>(child);
    }
  }
  return nullptr;
}

const dom::Element* NextElementSibling(const dom::Node* node)
{
  const dom::Node* parent = node->parent();
  if (parent == nullptr) {
    return nullptr;
  }
  bool seen = false;
  for (dom::Node* child : parent->ChildNodes()) {
    if (seen && child->node_type() == dom::NodeType::kElement) {
      return static_cast<const dom::Element*>(child);
    }
    if (child == node) {
      seen = true;
    }
  }
  return nullptr;
}

// 1-based index among element siblings; 0 when there are no element siblings.
int ElementIndex(const dom::Node* node)
{
  const dom::Node* parent = node->parent();
  if (parent == nullptr) {
    return 0;
  }
  int index = 0;
  for (dom::Node* child : parent->ChildNodes()) {
    if (child->node_type() != dom::NodeType::kElement) {
      continue;
    }
    ++index;
    if (child == node) {
      return index;
    }
  }
  return 0;
}

// 1-based position of |node| among its element siblings with the same tag
// name (:nth-of-type semantics, Selectors 4 §4.6).
int ElementTypeIndex(const dom::Node* node)
{
  if (node->node_type() != dom::NodeType::kElement) {
    return 0;
  }
  const dom::Node* parent = node->parent();
  if (parent == nullptr) {
    return 0;
  }
  const std::string_view tag = static_cast<const dom::Element*>(node)->tag_name();
  int index = 0;
  for (dom::Node* child : parent->ChildNodes()) {
    if (child->node_type() != dom::NodeType::kElement) {
      continue;
    }
    if (static_cast<const dom::Element*>(child)->tag_name() != tag) {
      continue;
    }
    ++index;
    if (child == node) {
      return index;
    }
  }
  return 0;
}

// True when |index| matches the An+B formula (1-based).  |a| == 0 reduces to
// index == b.
bool AnBMatches(int index, int a, int b)
{
  if (index <= 0) {
    return false;
  }
  if (a == 0) {
    return index == b;
  }
  const int diff = index - b;
  return diff % a == 0 && (a > 0 ? diff >= 0 : diff <= 0) && diff / a >= 0;
}

// Parses an+b (e.g. "2n+1", "-n+3", "odd", "even") into (a, b) with b as the
// 1-based matching positions offset.  Returns false for "n" alone which needs
// special handling.
bool ParseAnB(std::string_view text, int& a, int& b)
{
  std::string_view t = text;
  while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) {
    t.remove_prefix(1);
  }
  while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) {
    t.remove_suffix(1);
  }
  if (t == "odd") {
    a = 2;
    b = 1;
    return true;
  }
  if (t == "even") {
    a = 2;
    b = 0;
    return true;
  }
  std::size_t i = 0;
  int sign = 1;
  if (i < t.size() && (t[i] == '+' || t[i] == '-')) {
    sign = (t[i] == '-') ? -1 : 1;
    ++i;
  }
  int number = 0;
  bool has_number = false;
  while (i < t.size() && t[i] >= '0' && t[i] <= '9') {
    number = number * 10 + (t[i] - '0');
    has_number = true;
    ++i;
  }
  if (i < t.size() && (t[i] == 'n' || t[i] == 'N')) {
    ++i;
    a = sign * (has_number ? number : 1);
    int b_sign = 1;
    bool has_b = false;
    if (i < t.size() && (t[i] == '+' || t[i] == '-')) {
      b_sign = (t[i] == '-') ? -1 : 1;
      ++i;
      int b_number = 0;
      while (i < t.size() && t[i] >= '0' && t[i] <= '9') {
        b_number = b_number * 10 + (t[i] - '0');
        has_b = true;
        ++i;
      }
      if (!has_b) {
        return false;
      }
      b = b_sign * b_number;
    } else {
      b = 0;
    }
    return i == t.size();
  }
  if (i == t.size()) {
    a = 0;
    b = sign * number;
    return has_number;
  }
  return false;
}

bool AttributeMatches(const dom::Element& element, const AttributeSelector& attr)
{
  const std::optional<std::string_view> actual = element.GetAttribute(attr.name);
  if (!actual.has_value()) {
    return false;
  }
  if (attr.op.empty()) {
    return true;
  }
  const std::string& value = attr.value.value();
  const std::string_view text = actual.value();
  // With an empty value, only "=" can match (an attribute whose value is the
  // empty string).  The other operators (^= $= *= |= ~=) treat "" as a
  // substring/prefix/suffix of every string, which would make them match any
  // element carrying the attribute; the spec requires them to never match.
  if (value.empty() && attr.op != "=") {
    return false;
  }
  if (attr.op == "=") {
    return text == value;
  }
  if (attr.op == "~=") {
    std::size_t pos = 0;
    for (;;) {
      while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
        ++pos;
      }
      const std::size_t start = pos;
      while (pos < text.size() && text[pos] != ' ' && text[pos] != '\t') {
        ++pos;
      }
      if (pos > start && text.substr(start, pos - start) == value) {
        return true;
      }
      if (pos >= text.size()) {
        break;
      }
    }
    return false;
  }
  if (attr.op == "|=") {
    return text == value ||
           (text.size() > value.size() && text.substr(0, value.size() + 1) == value + "-");
  }
  if (attr.op == "^=") {
    return text.rfind(value, 0) == 0;
  }
  if (attr.op == "$=") {
    return text.size() >= value.size() && text.substr(text.size() - value.size()) == value;
  }
  if (attr.op == "*=") {
    return text.find(value) != std::string_view::npos;
  }
  return false;
}

// True when |candidate| is |target| itself or an ancestor of |target|.  Used
// for :hover/:active: an ancestor of the hovered/activated element is also in
// that state, so selectors like ".dropdown:hover .dropdown-content" match.
bool IsSelfOrAncestor(const dom::Element* candidate, const dom::Element* target)
{
  for (const dom::Node* n = target; n != nullptr; n = n->parent()) {
    if (n == candidate) {
      return true;
    }
  }
  return false;
}

bool PseudoClassMatches(const dom::Element& element,
                        std::string_view pseudo,
                        const MatchState* state)
{
  if (pseudo == "root") {
    // :root matches the document's root element (the <html> element).
    const dom::Node* parent = element.parent();
    return parent != nullptr && parent->node_type() == dom::NodeType::kDocument;
  }
  if (pseudo == "checked") {
    // :checked (HTML §4.10.5.3 + Selectors 4): shared with the DOM query
    // subset so both matchers agree (one source of truth for checkedness --
    // see dom::MatchesCheckedPseudo).
    return dom::MatchesCheckedPseudo(element);
  }
  if (pseudo == "first-child") {
    return PreviousElementSibling(&element) == nullptr;
  }
  if (pseudo == "last-child") {
    return NextElementSibling(&element) == nullptr;
  }
  if (pseudo.rfind("nth-child", 0) == 0) {
    const std::size_t open = pseudo.find('(');
    const std::size_t close = pseudo.find(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
      return false;
    }
    int a = 0;
    int b = 0;
    if (!ParseAnB(pseudo.substr(open + 1, close - open - 1), a, b)) {
      return false;
    }
    return AnBMatches(ElementIndex(&element), a, b);
  }
  if (pseudo.rfind("nth-of-type", 0) == 0) {
    const std::size_t open = pseudo.find('(');
    const std::size_t close = pseudo.find(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
      return false;
    }
    int a = 0;
    int b = 0;
    if (!ParseAnB(pseudo.substr(open + 1, close - open - 1), a, b)) {
      return false;
    }
    return AnBMatches(ElementTypeIndex(&element), a, b);
  }
  if (pseudo == "first-of-type") {
    return ElementTypeIndex(&element) == 1;
  }
  if (pseudo == "last-of-type") {
    if (ElementTypeIndex(&element) == 0) {
      return false;
    }
    const dom::Node* parent = element.parent();
    const std::string_view tag = element.tag_name();
    bool seen_self = false;
    for (dom::Node* child : parent->ChildNodes()) {
      if (child == static_cast<const dom::Node*>(&element)) {
        seen_self = true;
        continue;
      }
      if (child->node_type() != dom::NodeType::kElement) {
        continue;
      }
      if (seen_self && static_cast<const dom::Element*>(child)->tag_name() == tag) {
        return false;
      }
    }
    return true;
  }
  if (pseudo == "link" || pseudo == "any-link") {
    // A hyperlink source anchor (HTML Living Standard): <a>/<area> with href.
    const std::string_view tag = element.tag_name();
    return (tag == "a" || tag == "area") && element.HasAttribute("href");
  }
  if (pseudo == "visited") {
    // No visited-state tracking yet; treating all links as unvisited is
    // explicitly permitted by CSS2.2 §5.11.2 as a privacy measure.
    return false;
  }
  if (pseudo == "hover") {
    return state != nullptr && state->hovered != nullptr &&
           IsSelfOrAncestor(&element, state->hovered);
  }
  if (pseudo == "active") {
    return state != nullptr && state->active != nullptr &&
           IsSelfOrAncestor(&element, state->active);
  }
  if (pseudo.rfind("not(", 0) == 0 && pseudo.size() >= 5 && pseudo.back() == ')') {
    // :not(simple-selector) subset: type, #id, .class, [attr].  Nested
    // :not() / combinators are out of scope.
    const std::string_view inner = pseudo.substr(4, pseudo.size() - 5);
    CompoundSelector negated;
    if (!ParseCompound(inner, negated)) {
      return false;
    }
    return !CompoundMatches(element, negated, state);
  }
  if (pseudo.rfind("has(", 0) == 0 && pseudo.size() >= 5 && pseudo.back() == ')') {
    // :has(<relative selector list>) (Selectors 4 §4.5).  Baidu's pages use
    // it heavily (html:has(.feed-list-wrapper), .mnav:has(.s-top-ai-tab...)),
    // so an unsupported :has() silently dropped many of their rules.
    return HasMatches(element, std::string_view(pseudo).substr(4, pseudo.size() - 5), state);
  }
  return false;
}

bool CompoundMatches(const dom::Element& element,
                     const CompoundSelector& compound,
                     const MatchState* state)
{
  if (compound.tag.has_value() && *compound.tag != element.tag_name()) {
    return false;
  }
  if (compound.id.has_value()) {
    const std::optional<std::string_view> id = element.Id();
    if (!id.has_value() || *id != *compound.id) {
      return false;
    }
  }
  for (const std::string& cls : compound.classes) {
    const std::vector<std::string_view> classes = element.ClassList();
    bool found = false;
    for (const std::string_view c : classes) {
      if (c == cls) {
        found = true;
        break;
      }
    }
    if (!found) {
      return false;
    }
  }
  for (const AttributeSelector& attr : compound.attributes) {
    if (!AttributeMatches(element, attr)) {
      return false;
    }
  }
  for (const std::string& pseudo : compound.pseudo_classes) {
    if (!PseudoClassMatches(element, pseudo, state)) {
      return false;
    }
  }
  return true;
}

bool MatchOnElement(const dom::Element& element,
                    const ComplexSelector& selector,
                    std::size_t index,
                    const MatchState* state)
{
  if (!CompoundMatches(element, selector.compounds[index], state)) {
    return false;
  }
  if (index == 0) {
    return true;
  }
  const Combinator combinator = selector.combinators[index - 1];
  const dom::Node* parent = element.parent();
  if (combinator == Combinator::kChild) {
    if (parent == nullptr || parent->node_type() != dom::NodeType::kElement) {
      return false;
    }
    return MatchOnElement(*static_cast<const dom::Element*>(parent), selector, index - 1, state);
  }
  if (combinator == Combinator::kNextSibling) {
    const dom::Element* prev = PreviousElementSibling(&element);
    return prev != nullptr && MatchOnElement(*prev, selector, index - 1, state);
  }
  if (combinator == Combinator::kSubsequentSibling) {
    const dom::Element* prev = PreviousElementSibling(&element);
    while (prev != nullptr) {
      if (MatchOnElement(*prev, selector, index - 1, state)) {
        return true;
      }
      prev = PreviousElementSibling(prev);
    }
    return false;
  }
  // Descendant.
  for (const dom::Node* ancestor = parent; ancestor != nullptr; ancestor = ancestor->parent()) {
    if (ancestor->node_type() == dom::NodeType::kElement &&
        MatchOnElement(*static_cast<const dom::Element*>(ancestor), selector, index - 1, state)) {
      return true;
    }
  }
  return false;
}

// Calls |visit| for every element related to |element| by |combinator| in the
// forward (anchor -> related) direction; stops at the first true result.
// :has() is matched forwards from the anchor, unlike normal selectors, which
// are matched backwards from their subject.
template <typename Visit>
bool AnyDescendant(const dom::Element& element, Visit&& visit)
{
  for (dom::Node* child : element.ChildNodes()) {
    if (child->node_type() != dom::NodeType::kElement) {
      continue;
    }
    const dom::Element& child_element = *static_cast<const dom::Element*>(child);
    if (visit(child_element) || AnyDescendant(child_element, visit)) {
      return true;
    }
  }
  return false;
}

template <typename Visit>
bool AnyRelated(const dom::Element& element, Combinator combinator, Visit&& visit)
{
  switch (combinator) {
  case Combinator::kChild:
    for (dom::Node* child : element.ChildNodes()) {
      if (child->node_type() == dom::NodeType::kElement &&
          visit(*static_cast<const dom::Element*>(child))) {
        return true;
      }
    }
    return false;
  case Combinator::kNextSibling: {
    const dom::Element* next = NextElementSibling(&element);
    return next != nullptr && visit(*next);
  }
  case Combinator::kSubsequentSibling:
    for (const dom::Element* sibling = NextElementSibling(&element); sibling != nullptr;
         sibling = NextElementSibling(sibling)) {
      if (visit(*sibling)) {
        return true;
      }
    }
    return false;
  case Combinator::kDescendant:
    break;
  }
  return AnyDescendant(element, visit);
}

// Matches |selector| forwards starting at |current| (which already matched
// compounds[index]), following combinators towards the right.
bool MatchRelativeFrom(const dom::Element& current,
                       const ComplexSelector& selector,
                       std::size_t index,
                       const MatchState* state)
{
  if (index + 1 >= selector.compounds.size()) {
    return true;
  }
  const Combinator combinator = selector.combinators[index];
  return AnyRelated(current, combinator, [&](const dom::Element& candidate) {
    return CompoundMatches(candidate, selector.compounds[index + 1], state) &&
           MatchRelativeFrom(candidate, selector, index + 1, state);
  });
}

bool HasMatches(const dom::Element& element, std::string_view args, const MatchState* state)
{
  for (std::string_view part : SplitOnCommas(args)) {
    while (!part.empty() && IsWhitespace(part.front())) {
      part.remove_prefix(1);
    }
    while (!part.empty() && IsWhitespace(part.back())) {
      part.remove_suffix(1);
    }
    if (part.empty()) {
      continue;
    }
    Combinator leading = Combinator::kDescendant;
    if (part.front() == '>') {
      leading = Combinator::kChild;
      part.remove_prefix(1);
    } else if (part.front() == '+') {
      leading = Combinator::kNextSibling;
      part.remove_prefix(1);
    } else if (part.front() == '~') {
      leading = Combinator::kSubsequentSibling;
      part.remove_prefix(1);
    }
    ComplexSelector selector;
    if (!ParseComplex(part, selector)) {
      continue; // an unsupported argument matches nothing
    }
    const bool matched = AnyRelated(element, leading, [&](const dom::Element& candidate) {
      return CompoundMatches(candidate, selector.compounds[0], state) &&
             MatchRelativeFrom(candidate, selector, 0, state);
    });
    if (matched) {
      return true;
    }
  }
  return false;
}

void CompoundSpecificity(const CompoundSelector& compound, Specificity& out)
{
  if (compound.tag.has_value()) {
    ++out.c;
  }
  if (compound.id.has_value()) {
    ++out.a;
  }
  out.b += static_cast<unsigned>(compound.classes.size());
  out.b += static_cast<unsigned>(compound.attributes.size());
  for (const std::string& pseudo : compound.pseudo_classes) {
    // :has() and :not() take the specificity of their most specific
    // argument (Selectors 4 §17), not one class like a plain pseudo-class.
    const bool functional = pseudo.size() >= 5 && pseudo.back() == ')' &&
                             (pseudo.rfind("has(", 0) == 0 || pseudo.rfind("not(", 0) == 0);
    if (!functional) {
      ++out.b;
      continue;
    }
    Specificity best;
    for (const ComplexSelector& argument :
         ParseSelectorList(std::string_view(pseudo).substr(4, pseudo.size() - 5))) {
      const Specificity argument_specificity = SelectorSpecificity(argument);
      if (best < argument_specificity) {
        best = argument_specificity;
      }
    }
    out.a += best.a;
    out.b += best.b;
    out.c += best.c;
  }
}

} // namespace

Specificity SelectorSpecificity(const ComplexSelector& selector)
{
  Specificity out;
  for (const CompoundSelector& compound : selector.compounds) {
    CompoundSpecificity(compound, out);
  }
  return out;
}

std::vector<ComplexSelector> ParseSelectorList(std::string_view text)
{
  std::vector<ComplexSelector> result;
  for (const std::string_view part : SplitOnCommas(text)) {
    ComplexSelector selector;
    if (ParseComplex(part, selector)) {
      result.push_back(std::move(selector));
    }
  }
  return result;
}

bool MatchesSelector(const dom::Element& element,
                     const ComplexSelector& selector,
                     const MatchState* state)
{
  return MatchOnElement(element, selector, selector.compounds.size() - 1, state);
}

Specificity MatchingSpecificity(const dom::Element& element, std::string_view selector_list)
{
  Specificity best;
  for (const ComplexSelector& selector : ParseSelectorList(selector_list)) {
    if (MatchesSelector(element, selector)) {
      const Specificity spec = SelectorSpecificity(selector);
      if (best < spec) {
        best = spec;
      }
    }
  }
  return best;
}

} // namespace neko::dom
