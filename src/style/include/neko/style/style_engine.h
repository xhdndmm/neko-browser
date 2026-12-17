#pragma once

#include "neko/css/stylesheet.h"
#include "neko/dom/element.h"
#include "neko/style/computed_style.h"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace neko::style {

// Precomputed cascade index entry: one stylesheet rule with its per-selector
// specificities (computed once instead of per element) and its global order.
struct IndexedCascadeRule
{
  const css::StyleRule* rule = nullptr;
  const css::StyleSheet* sheet = nullptr; // same lifetime as rule
  std::vector<css::Specificity> specificities;
  int order = 0;
};

// Buckets rules by the key of their rightmost compound selector so per-element
// matching only considers candidate rules instead of every rule in every
// sheet (the standard CSS engine rule-hash).  A rule is added to the bucket of
// each of its selectors' rightmost keys (id, or each class, or tag, or the
// universal bucket), which never misses a match; full matching still runs on
// the candidates.
struct CascadeBuckets
{
  std::vector<IndexedCascadeRule> rules;
  std::unordered_map<std::string, std::vector<int>> by_id;
  std::unordered_map<std::string, std::vector<int>> by_class;
  std::unordered_map<std::string, std::vector<int>> by_tag;
  std::vector<int> universal;
};

// Computes per-element computed styles for a document.
//
// Pipeline: UA stylesheet + <style> author sheets + external sheets + inline
// style attribute -> selector matching -> cascade (importance > specificity >
// order) -> inheritance -> computed style.  See docs/design/style.md.
class StyleEngine
{
public:
  StyleEngine() = default;

  // Computes styles for every element in |document|.  Author sheets are
  // collected from <style> elements plus any stylesheets registered via
  // SetExternalStylesheets (fetched from <link rel=stylesheet> by the browser
  // layer); inline styles come from the style attribute.  Idempotent for a
  // fresh document.
  void ApplyStyles(dom::Document& document);

  // Recomputes the cascade for the elements an attribute/class mutation on
  // |roots| can affect — each root's subtree plus the subtrees of its later
  // siblings (a mutated element can be the left side of a sibling
  // combinator; with no :has() in the supported selector set ancestors never
  // depend on descendants) — and leaves every other cached computed style
  // untouched.  Returns true when at least one computed style actually
  // changed, i.e. when layout/paint must follow.
  //
  // Attribute/class mutations only: structural edits reorder siblings
  // (:nth-child and friends) and must go through ApplyStyles.  Requires a
  // prior ApplyStyles on the same document.
  bool RestyleAffected(const std::vector<dom::Element*>& roots);

  // CSS pixels for @media and viewport units. Returns true when cached
  // computed values need refreshing. Before layout the default is 800x600.
  bool SetViewport(float width, float height);

  // All @font-face rules collected from <style> elements and externally
  // loaded stylesheets, in application order.
  std::vector<css::FontFaceRule> FontFaces() const;

  // Registers author stylesheets loaded from external <link rel=stylesheet>
  // resources.  They are applied after the document's <style> elements and
  // persist across ApplyStyles/ReapplyStyles calls.  The browser layer fetches
  // and parses the CSS, then hands the parsed sheets here.
  void SetExternalStylesheets(std::vector<css::StyleSheet> sheets);

  // CSSOM read access (document.styleSheets).  The document's author sheets
  // (from <style> elements) come first, in document order, followed by any
  // external sheets registered via SetExternalStylesheets.
  const std::vector<css::StyleSheet>& author_sheets() const
  {
    return author_sheets_;
  }
  const std::vector<css::StyleSheet>& external_sheets() const
  {
    return external_sheets_;
  }
  // The parsed <style> element -> (original text, parsed sheet) cache; exposed
  // so the browser layer can enumerate each inline sheet's raw source text.
  const std::unordered_map<const dom::Element*, std::pair<std::string, css::StyleSheet>>&
  style_sheet_cache() const
  {
    return author_parse_cache_;
  }

  // Replaces the Nth author sheet (index into author_sheets(), i.e. the Nth
  // <style> element in document order) with freshly parsed |text|.  Used by
  // document.styleSheets insertRule()/deleteRule().  The caller is expected to
  // keep the underlying <style> element's text in sync (via ReapplyStyles) so
  // later ApplyStyles passes persist the change.
  void SetAuthorSheetText(std::size_t index, const std::string& text);

  // Returns the computed style for |element|.  The element must belong to a
  // document that ApplyStyles() was called on; otherwise a default style is
  // returned.
  const ComputedStyle& StyleFor(const dom::Element& element) const;

  // Dynamic interaction state driving the :hover / :active pseudo-classes.
  // The pointers must reference elements in the styled document (or be null).
  // Changing either state requires a subsequent ApplyStyles()/ReapplyStyles()
  // for the new styles to take effect.
  void SetHoveredElement(const dom::Element* element)
  {
    hovered_ = element;
  }
  void SetActiveElement(const dom::Element* element)
  {
    active_ = element;
  }

private:
  void ComputeElement(dom::Element& element, const ComputedStyle& inherited, float root_font_size);
  void BuildCascadeIndex(dom::Document& document);

  std::unordered_map<const dom::Element*, ComputedStyle> styles_;
  std::vector<css::StyleSheet> author_sheets_;
  std::vector<css::StyleSheet> external_sheets_;
  std::unique_ptr<CascadeBuckets> buckets_;

  // Dynamic interaction state for :hover / :active matching.
  const dom::Element* hovered_ = nullptr;
  const dom::Element* active_ = nullptr;
  float viewport_width_ = 800;
  float viewport_height_ = 600;

  // Parsed <style> element text, keyed by the element: re-parsing identical
  // <style> content on every ReapplyStyles pass (scripts mutate the DOM every
  // timer tick) is expensive, so sheets are reused while the text is
  // unchanged.  Entries for removed elements are pruned each ApplyStyles.
  std::unordered_map<const dom::Element*, std::pair<std::string, css::StyleSheet>>
      author_parse_cache_;
};

} // namespace neko::style
