#include "neko/renderer/page.h"

#include "neko/base/logging.h"
#include "neko/base/status.h"
#include "neko/base/thread_pool.h"
#include "neko/css/color.h"
#include "neko/graphics/font_selector.h"
#include "neko/html/parser.h"
#include "neko/image/svg_decoder.h"
#include "neko/paint/painter.h"
#include "neko/paint/svg_text_shaper.h"

#include "inline_svg.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>

namespace neko::renderer {
namespace {

// Monotonic clock in milliseconds; the default source of animation time
// (overridable per page for tests via SetAnimationClockForTesting).
double SteadyNowMs()
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Depth-first search for the first layout box owned by |target| (block-level
// boxes and atomic inline boxes carry the element's own geometry).
const layout::LayoutBox* FindElementBox(const layout::LayoutBox& box, const dom::Element* target)
{
  if (box.element == target) {
    return &box;
  }
  for (const auto& child : box.children) {
    if (const layout::LayoutBox* hit = FindElementBox(*child, target)) {
      return hit;
    }
  }
  for (const layout::Line& line : box.lines) {
    for (const layout::InlineBox& ib : line.boxes) {
      if (ib.block_box != nullptr) {
        if (const layout::LayoutBox* hit = FindElementBox(*ib.block_box, target)) {
          return hit;
        }
      }
    }
  }
  for (const auto& child : box.positioned_children) {
    if (const layout::LayoutBox* hit = FindElementBox(*child, target)) {
      return hit;
    }
  }
  for (const auto& f : box.floats) {
    if (const layout::LayoutBox* hit = FindElementBox(*f, target)) {
      return hit;
    }
  }
  return nullptr;
}

// Aggregates the laid-out fragments of an element that has no box of its own
// (inline text runs and replaced inline atoms such as <img>), returning the
// union rectangle in document coordinates.
bool CollectFragmentRect(const layout::LayoutBox& box,
                         const dom::Element* target,
                         float& min_x,
                         float& min_y,
                         float& max_right,
                         float& max_bottom)
{
  bool found = false;
  const auto add = [&](float x, float y, float w, float h) {
    const float right = x + w;
    const float bottom = y + h;
    if (!found) {
      min_x = x;
      min_y = y;
      max_right = right;
      max_bottom = bottom;
      found = true;
    } else {
      min_x = std::min(min_x, x);
      min_y = std::min(min_y, y);
      max_right = std::max(max_right, right);
      max_bottom = std::max(max_bottom, bottom);
    }
  };
  for (const layout::Line& line : box.lines) {
    for (const layout::TextRun& run : line.runs) {
      if (run.element == target) {
        const float w =
            run.width > 0 ? run.width : static_cast<float>(run.text.size()) * run.font_size;
        add(run.x, run.y, w, run.font_size);
      }
    }
    for (const layout::InlineBox& ib : line.boxes) {
      if (ib.element == target) {
        // The box carries the element's own geometry; the image only refines
        // the size when the CSS box has none.  Matching on the element (not
        // on a decoded image) matters: geometry queries run *before* the
        // subresource fetch attaches the pixels — that query is exactly what
        // IntersectionObserver needs to decide a lazy image is in view.
        float w = ib.width;
        float h = ib.height;
        if (w <= 0 && ib.image != nullptr) {
          w = static_cast<float>(ib.image->width);
        }
        if (h <= 0 && ib.image != nullptr) {
          h = static_cast<float>(ib.image->height);
        }
        add(ib.x, ib.y, w, h);
      }
      if (ib.block_box != nullptr &&
          CollectFragmentRect(*ib.block_box, target, min_x, min_y, max_right, max_bottom)) {
        found = true;
      }
    }
  }
  for (const auto& child : box.children) {
    if (CollectFragmentRect(*child, target, min_x, min_y, max_right, max_bottom)) {
      found = true;
    }
  }
  for (const auto& child : box.positioned_children) {
    if (CollectFragmentRect(*child, target, min_x, min_y, max_right, max_bottom)) {
      found = true;
    }
  }
  for (const auto& f : box.floats) {
    if (CollectFragmentRect(*f, target, min_x, min_y, max_right, max_bottom)) {
      found = true;
    }
  }
  return found;
}

// True when |element| is a text-editing control whose caret the UI should
// draw and whose presence enables the input method.  <textarea> was excluded
// before, and range/color/checkbox/etc. generate no editable text caret.
bool IsTextCaretControl(const dom::Element& element)
{
  const std::string_view tag = element.tag_name();
  if (tag == "textarea") {
    return true;
  }
  if (tag != "input") {
    return false;
  }
  std::string type = std::string(element.GetAttribute("type").value_or("text"));
  for (char& c : type) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (type.empty()) {
    type = "text";
  }
  // <input type=number> is keyboard-editable in this engine (see the browser
  // layer's IsKeyboardEditableControl), so it keeps a caret too.
  static constexpr std::string_view kNonTextTypes[] = {"hidden",
                                                       "date",
                                                       "month",
                                                       "week",
                                                       "time",
                                                       "datetime-local",
                                                       "range",
                                                       "color",
                                                       "checkbox",
                                                       "radio",
                                                       "file",
                                                       "submit",
                                                       "reset",
                                                       "button",
                                                       "image"};
  for (const std::string_view non_text : kNonTextTypes) {
    if (type == non_text) {
      return false;
    }
  }
  return true;
}

bool FindCaretGeometry(const layout::LayoutBox& box,
                       const dom::Element* target,
                       const graphics::FontRegistry& fonts,
                       float& x,
                       float& y,
                       float& height)
{
  for (const layout::Line& line : box.lines) {
    for (const layout::TextRun& run : line.runs) {
      if (run.element == target) {
        // The caret sits at the control's selection offset, not always at the
        // end of the run (the old behaviour ignored clicks/arrow keys/IME).
        // The state is owned by the element and shared with the JS selection
        // API; fall back to the end when it has never been initialized.
        std::size_t caret = dom::Utf16Length(run.text);
        if (const dom::TextControlState* state = target->text_control_state(); state != nullptr) {
          caret = std::min(state->selection_start, caret);
        }
        const std::size_t prefix_bytes = dom::Utf8OffsetForUtf16Offset(run.text, caret);
        const std::string_view prefix(run.text.data(), prefix_bytes);
        const float prefix_width =
            fonts.SelectorFor(run.font_family, run.font_weight, run.font_italic)
                ->TextWidth(prefix, run.font_size);
        x = run.x + prefix_width;
        y = run.y;
        height = line.height;
        return true;
      }
    }
    for (const layout::InlineBox& inline_box : line.boxes) {
      if (inline_box.block_box != nullptr &&
          FindCaretGeometry(*inline_box.block_box, target, fonts, x, y, height)) {
        return true;
      }
    }
  }
  for (const auto& child : box.children) {
    if (FindCaretGeometry(*child, target, fonts, x, y, height)) {
      return true;
    }
  }
  for (const auto& child : box.positioned_children) {
    if (FindCaretGeometry(*child, target, fonts, x, y, height)) {
      return true;
    }
  }
  for (const auto& floating : box.floats) {
    if (FindCaretGeometry(*floating, target, fonts, x, y, height)) {
      return true;
    }
  }
  return false;
}

// Depth-first hit-test over the layout tree.  Returns the innermost element
// whose content contains (x, y): block children and inline runs are searched
// before the box's own border box so deeper content wins.
//
// |scroll_y| is the viewport scroll offset the caller's y was taken at.
// position: fixed boxes are laid out at their scroll-0 viewport position and
// pinned out of the scroll shift at paint time, so a fixed subtree is
// compared in viewport space (y - scroll_y) to match what is on screen.
const dom::Element* ElementAt(const layout::LayoutBox& box,
                              float x,
                              float y,
                              float scroll_y,
                              bool in_fixed,
                              const style::StyleEngine& styles)
{
  // pointer-events: none (CSS UI 4 §6.6) makes the element transparent to
  // hit testing: decorative overlays (baidu.com's chat-input wrapper layers)
  // cover real controls and rely on clicks passing through.  The property is
  // inherited, so checking each candidate's computed value also honours a
  // descendant's pointer-events:auto re-enable.
  const auto hittable = [&styles](const dom::Element* element) -> bool {
    if (element == nullptr) {
      return false;
    }
    return styles.StyleFor(*element).pointer_events != style::PointerEvents::kNone;
  };
  if (!in_fixed && box.style.position == style::Position::kFixed) {
    y -= scroll_y;
    in_fixed = true;
  }
  // Positioned descendants paint on top of the in-flow content (CSS 2.1
  // Appendix E; the painter emits them last), so they are hit-tested first —
  // topmost (last painted) wins.  Without this an expanded dropdown menu was
  // visible but unclickable.
  for (auto it = box.positioned_children.rbegin(); it != box.positioned_children.rend(); ++it) {
    if (const dom::Element* hit = ElementAt(**it, x, y, scroll_y, in_fixed, styles)) {
      return hit;
    }
  }
  for (const auto& child : box.children) {
    if (const dom::Element* hit = ElementAt(*child, x, y, scroll_y, in_fixed, styles)) {
      return hit;
    }
  }
  for (const layout::Line& line : box.lines) {
    // Atomic inline boxes (replaced <img>, inline-block) sit in line.boxes;
    // an inline-block's inner box is translated to absolute coordinates, so
    // recurse into it to resolve clicks on its content too.
    for (const layout::InlineBox& ib : line.boxes) {
      if (ib.block_box != nullptr) {
        // Recurse into the inline-block even when the point is outside its
        // border box: a positioned descendant may overflow it (an expanded
        // dropdown menu extends below its trigger, and hovering the menu must
        // keep the ancestor's :hover true so the menu stays open).
        if (const dom::Element* hit = ElementAt(*ib.block_box, x, y, scroll_y, in_fixed, styles)) {
          return hit;
        }
      } else if (ib.image != nullptr) {
        if (x >= ib.x && x < ib.x + ib.width && y >= ib.y && y < ib.y + ib.height &&
            hittable(ib.element)) {
          return ib.element;
        }
      }
    }
    for (const layout::TextRun& run : line.runs) {
      // Prefer the measured width; fall back to the monospace model for runs
      // built without a font (width stays 0 only in that case).
      const float width =
          run.width > 0 ? run.width : static_cast<float>(run.text.size()) * run.font_size;
      if (x >= run.x && x < run.x + width && y >= run.y && y < run.y + run.font_size &&
          hittable(run.element)) {
        return run.element;
      }
    }
  }
  // Floats paint after in-flow block content and before the box's own
  // background is hit (CSS 2.1 Appendix E).  The page's search form places the
  // logo and the AI input wrapper in floats, so omitting them made those
  // controls visible but unclickable (clicks fell through to the form
  // wrapper).  Text runs are checked above so inline content still wins over
  // an overlapping float.
  for (const auto& floating : box.floats) {
    if (const dom::Element* hit = ElementAt(*floating, x, y, scroll_y, in_fixed, styles)) {
      return hit;
    }
  }
  // A click on the box's own border box (padding/background, or an empty
  // block-level element) resolves to the box itself.
  if (x >= box.x && x < box.x + box.width && y >= box.y && y < box.y + box.height &&
      hittable(box.element)) {
    return box.element;
  }
  return nullptr;
}

} // namespace

// The clock driving animated images and video playback; caller must hold
// mutex_.  Tests replace it so frame timing does not depend on the wall clock.
double Page::NowMs() const
{
  return animation_clock_ ? animation_clock_() : SteadyNowMs();
}

void Page::SetAnimationClockForTesting(std::function<double()> now_ms)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  animation_clock_ = std::move(now_ms);
}

Page::Page()
{
  // Touch the default sans-serif selector so the first layout/paint pass does
  // not pay the font-discovery cost; failure is fine (8x8 fallback).
  fonts_.SelectorFor("sans-serif");
}

void Page::LoadHtmlImpl(std::string_view bytes, base::encoding::Charset charset)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  // The HTML tokenizer consumes UTF-8; transcode the raw bytes (per WHATWG
  // the BOM, if present, overrides the label) before parsing.
  const std::string utf8 = base::encoding::DecodeToUtf8(bytes, charset);
  document_charset_ = charset;
  document_ = html::Parser(utf8).Parse();
  ++document_version_;
  // The old document is gone: stale hover/active pointers must not survive
  // into the next cascade pass (they would dangle and be dereferenced while
  // matching :hover/:active).
  styles_.SetHoveredElement(nullptr);
  styles_.SetActiveElement(nullptr);
  focused_element_ = nullptr;
  styles_.ApplyStyles(*document_);
  styles_current_ = true;
  root_.reset();
  InvalidateLayout();
  // The old DOM is gone; image entries keyed by element address are stale.
  images_.clear();
  claimed_image_sources_.clear();
  inline_svg_rasters_.clear();
  pending_image_events_.clear();
  animation_states_.clear();
  display_list_.reset();
  BumpVersion();
}

base::Result<void> Page::LoadHtml(std::string_view html)
{
  const base::encoding::Charset detected = base::encoding::DetectHtmlCharset(html, std::nullopt);
  LoadHtmlImpl(html, detected);
  return base::Ok();
}

base::encoding::Charset Page::document_charset() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return document_charset_;
}

base::Result<void> Page::LoadHtml(std::string_view bytes, base::encoding::Charset http_hint)
{
  const base::encoding::Charset detected = base::encoding::DetectHtmlCharset(bytes, http_hint);
  LoadHtmlImpl(bytes, detected);
  return base::Ok();
}

void Page::ReapplyStyles()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  ReapplyStylesLocked();
}

void Page::SetHoveredElement(const dom::Element* element)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (document_ == nullptr) {
    return;
  }
  styles_.SetHoveredElement(element);
  ReapplyStylesLocked();
}

void Page::SetActiveElement(const dom::Element* element)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (document_ == nullptr) {
    return;
  }
  styles_.SetActiveElement(element);
  ReapplyStylesLocked();
}

void Page::SetFocusedElement(const dom::Element* element)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  focused_element_ = element;
}

bool Page::TryGetComputedStyle(const dom::Element* element,
                               style::ComputedStyle& style,
                               std::string& tag_name) const
{
  if (element == nullptr) {
    return false;
  }

  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (document_ == nullptr) {
    return false;
  }

  std::vector<const dom::Node*> stack{document_.get()};
  while (!stack.empty()) {
    const dom::Node* node = stack.back();
    stack.pop_back();
    if (node == element) {
      style = styles_.StyleFor(*element);
      tag_name = std::string(element->tag_name());
      return true;
    }
    for (const dom::Node* child : node->ChildNodes()) {
      stack.push_back(child);
    }
  }
  return false;
}

std::vector<std::pair<const dom::Element*, std::string>> Page::ImageSources() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return CollectImageSourcesLocked();
}

std::vector<std::pair<const dom::Element*, std::string>> Page::ClaimPendingImageSources()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::vector<std::pair<const dom::Element*, std::string>> pending;
  for (auto& [element, url] : CollectImageSourcesLocked()) {
    auto& claimed = claimed_image_sources_[element];
    if (claimed.insert(url).second) {
      pending.emplace_back(element, std::move(url));
    }
  }
  return pending;
}

std::vector<std::pair<const dom::Element*, std::string>> Page::CollectImageSourcesLocked() const
{
  std::vector<std::pair<const dom::Element*, std::string>> sources;
  if (document_ == nullptr) {
    return sources;
  }

  std::vector<const dom::Node*> stack{document_.get()};
  while (!stack.empty()) {
    const dom::Node* node = stack.back();
    stack.pop_back();
    if (node->node_type() == dom::NodeType::kElement) {
      const auto* element = static_cast<const dom::Element*>(node);
      if (element->tag_name() == "img") {
        if (const auto src = element->GetAttribute("src"); src.has_value()) {
          sources.emplace_back(element, std::string(*src));
        }
      }
      const style::ComputedStyle& computed_style = styles_.StyleFor(*element);
      if (computed_style.background_image.has_value() &&
          !computed_style.background_image->empty()) {
        sources.emplace_back(element, computed_style.background_image.value());
      }
    }
    for (const dom::Node* child : node->ChildNodes()) {
      stack.push_back(child);
    }
  }
  return sources;
}

std::vector<Page::VideoSource> Page::VideoSources() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::vector<VideoSource> sources;
  if (document_ == nullptr) {
    return sources;
  }

  std::vector<const dom::Node*> stack{document_.get()};
  while (!stack.empty()) {
    const dom::Node* node = stack.back();
    stack.pop_back();
    if (node->node_type() == dom::NodeType::kElement) {
      const auto* element = static_cast<const dom::Element*>(node);
      if (element->tag_name() == "video") {
        const auto src = element->GetAttribute("src");
        if (src.has_value() && !src->empty()) {
          sources.push_back(VideoSource{element,
                                        std::string(*src),
                                        element->HasAttribute("autoplay"),
                                        element->HasAttribute("loop")});
        }
      }
    }
    for (const dom::Node* child : node->ChildNodes()) {
      stack.push_back(child);
    }
  }
  return sources;
}

std::vector<css::FontFaceRule> Page::FontFaces() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return styles_.FontFaces();
}

const dom::Element* Page::FocusedElement() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return focused_element_;
}

std::optional<CaretGeometry> Page::FocusedCaretGeometry() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (focused_element_ == nullptr || root_ == nullptr || !IsTextCaretControl(*focused_element_)) {
    return std::nullopt;
  }
  CaretGeometry geometry;
  if (!FindCaretGeometry(
          *root_, focused_element_, fonts_, geometry.x, geometry.y, geometry.height)) {
    return std::nullopt;
  }
  geometry.x *= frame_scale();
  geometry.y *= frame_scale();
  geometry.height *= frame_scale();
  return geometry;
}

void Page::ReapplyStylesLocked()
{
  if (document_ == nullptr) {
    return;
  }
  styles_.ApplyStyles(*document_);
  styles_current_ = true;
  // The cascade just changed the computed styles the tree was built from.
  InvalidateLayout();
  // Rebuild the layout tree right away so the document/root stays consistent
  // for hit-testing and geometry queries even before the UI repaints (which
  // would otherwise see a null root and defer everything to its own pass).
  LayoutLocked(viewport_width_, viewport_height_, false);
  display_list_.reset();
  BumpVersion();
}

bool Page::ReapplyStylesFor(const std::vector<const dom::Element*>& roots)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (document_ == nullptr || roots.empty()) {
    return false;
  }
  std::vector<dom::Element*> mutable_roots;
  mutable_roots.reserve(roots.size());
  for (const dom::Element* element : roots) {
    mutable_roots.push_back(const_cast<dom::Element*>(element));
  }
  if (!styles_.RestyleAffected(mutable_roots)) {
    return false; // no computed style changed: layout and display list stay
  }
  styles_current_ = true;
  InvalidateLayout(); // computed styles changed under the tree
  LayoutLocked(viewport_width_, viewport_height_, false);
  display_list_.reset();
  BumpVersion();
  return true;
}

float Page::SetUserZoom(float factor)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const float requested = std::clamp(factor, kMinUserZoom, kMaxUserZoom);
  if (requested == user_zoom_) {
    return user_zoom_;
  }
  user_zoom_ = requested;
  // LayoutLocked also refreshes viewport-dependent styles when zoom changes.
  LayoutLocked(viewport_width_, viewport_height_, /*apply_styles=*/false);
  return user_zoom_;
}

float Page::user_zoom() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return user_zoom_;
}

namespace {

// ASCII-only case folding: what find-in-page matching uses.  Unicode case
// folding (Turkish dotted/dotless i, ß, ...) is NOT IMPLEMENTED.
char FoldAscii(char c)
{
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string FoldAsciiLower(std::string_view text)
{
  std::string out(text);
  for (char& c : out) {
    c = FoldAscii(c);
  }
  return out;
}

// Depth-first walk collecting every occurrence of the (already folded) needle
// inside the laid-out text runs, in document order, with its measured prefix
// offset so the highlight covers the matched characters rather than the run.
void CollectMatches(const layout::LayoutBox& box,
                    const graphics::FontRegistry& fonts,
                    const std::string& needle,
                    std::vector<FindMatch>& out)
{
  for (const auto& child : box.children) {
    CollectMatches(*child, fonts, needle, out);
  }
  for (const layout::Line& line : box.lines) {
    for (const layout::TextRun& run : line.runs) {
      if (run.text.empty()) {
        continue;
      }
      const std::string haystack = FoldAsciiLower(run.text);
      const graphics::FontSelector* selector =
          fonts.SelectorFor(run.font_family, run.font_weight, run.font_italic);
      std::size_t pos = haystack.find(needle);
      while (pos != std::string::npos) {
        const std::string_view text(run.text);
        const float prefix = selector->TextWidth(text.substr(0, pos), run.font_size);
        const float width = selector->TextWidth(text.substr(pos, needle.size()), run.font_size);
        out.push_back(FindMatch{run.x + prefix, run.y, width, run.font_size});
        pos = haystack.find(needle, pos + 1);
      }
    }
  }
}

} // namespace

// The single scale between CSS pixels and frame pixels: the user's zoom times the
// device scale factor.  Every conversion between the two spaces must use this --
// sprinkling two factors through twelve sites is how one of them silently keeps a
// 1x factor and a whole path lands at half resolution (HiDPI text was blurry for
// exactly that reason: the frame was rasterized at logical size and the window
// system scaled it up).
float Page::frame_scale() const
{
  return page_zoom_ * device_scale_;
}

void Page::SetDeviceScaleFactor(float scale)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  // A sane range: 1 is the classic display, 2-3 are common HiDPI, and anything
  // outside would be a caller bug rather than a display.
  device_scale_ = std::clamp(scale, 0.5f, 8.0f);
}

float Page::viewport_css_width() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return viewport_width_ / frame_scale();
}

float Page::viewport_css_height() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return viewport_height_ / frame_scale();
}

std::vector<FindMatch> Page::FindMatches(std::string_view query)
{
  std::vector<FindMatch> matches;
  if (query.empty()) {
    return matches;
  }
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (document_ == nullptr) {
    return matches;
  }
  if (root_ == nullptr) {
    // A script (or the find bar) may ask before the UI has laid the page out.
    LayoutLocked(viewport_width_ > 0 ? viewport_width_ : 800, viewport_height_);
  }
  if (root_ == nullptr) {
    return matches;
  }
  CollectMatches(*root_, fonts_, FoldAsciiLower(query), matches);
  // Every other geometry query reports device pixels; zoom scales this too.
  for (FindMatch& match : matches) {
    match.x *= frame_scale();
    match.y *= frame_scale();
    match.width *= frame_scale();
    match.height *= frame_scale();
  }
  return matches;
}

void Page::SetExternalStylesheets(std::vector<css::StyleSheet> sheets)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  styles_.SetExternalStylesheets(std::move(sheets));
  if (document_ == nullptr) {
    return;
  }
  ReapplyStylesLocked();
}

void Page::SetAuthorSheetText(std::size_t index, const std::string& text)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  styles_.SetAuthorSheetText(index, text);
  if (document_ == nullptr) {
    return;
  }
  ReapplyStylesLocked();
}

base::Result<void> Page::LoadFile(std::string_view path)
{
  std::ifstream in(std::string(path), std::ios::binary);
  if (!in.is_open()) {
    return base::Err(base::Error::Io("cannot open file: " + std::string(path)));
  }
  // rdbuf(), not istreambuf_iterator: GCC 13 reports a false-positive
  // -Wnull-dereference in libstdc++ under -O2 + -Werror (CI tsan job).
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return LoadHtml(buffer.str());
}

std::unique_lock<std::recursive_mutex> Page::AcquireDomLock()
{
  return std::unique_lock<std::recursive_mutex>(mutex_);
}

void Page::Layout(float viewport_width, float viewport_height)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  LayoutLocked(viewport_width, viewport_height);
}

void Page::LayoutLocked(float viewport_width, float viewport_height, bool apply_styles)
{
  if (document_ == nullptr) {
    return;
  }
  viewport_width_ = viewport_width;
  viewport_height_ = viewport_height;
  // The frame is in physical pixels. Page zoom and device scale affect the
  // CSS viewport. The body's own CSS zoom is a result of the cascade.
  const float scale = user_zoom_ * device_scale_;
  const bool resized = styles_.SetViewport(viewport_width_ / scale, viewport_height_ / scale);
  if (resized || (apply_styles && !styles_current_)) {
    styles_.ApplyStyles(*document_);
    styles_current_ = true;
  }
  // The document language picks the regional face of a CJK font collection
  // (Noto/Source Han face 0 is Japanese); see FontRegistry::SetLanguage.
  fonts_.SetLanguage(document_->Language());
  page_zoom_ = user_zoom_;
  if (dom::Element* html = document_->document_element()) {
    for (dom::Node* child : html->ChildNodes()) {
      if (child->node_type() != dom::NodeType::kElement) {
        continue;
      }
      auto* element = static_cast<dom::Element*>(child);
      if (element->tag_name() == "body") {
        page_zoom_ = styles_.StyleFor(*element).zoom * user_zoom_;
        break;
      }
    }
  }
  layout::LayoutEngine engine(styles_, &fonts_, this);
  root_ = engine.BuildLayoutTree(
      *document_, viewport_width / frame_scale(), viewport_height / frame_scale());
  RasterizeInlineSvgImagesLocked();
  display_list_.reset();
  BumpVersion();
}

image::SvgTextShaper Page::MakeSvgTextShaper() const
{
  return paint::CreateSvgTextShaper(fonts_);
}

namespace {

// Parses a presentational width/height attribute as a plain non-negative
// integer (the only form the layout engine treats as a definite size).
std::optional<long> ParseDimensionAttribute(const dom::Element& element, std::string_view name)
{
  const std::optional<std::string_view> raw = element.GetAttribute(name);
  if (!raw.has_value()) {
    return std::nullopt;
  }
  auto is_space = [](char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
  };
  std::size_t begin = 0;
  std::size_t end = raw->size();
  while (begin < end && is_space(raw->at(begin))) {
    ++begin;
  }
  while (end > begin && is_space(raw->at(end - 1))) {
    --end;
  }
  if (begin == end) {
    return std::nullopt;
  }
  long value = 0;
  for (std::size_t i = begin; i < end; ++i) {
    const char c = raw->at(i);
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    value = value * 10 + (c - '0');
    if (value > 1000000) {
      return std::nullopt;
    }
  }
  return value;
}

// True when the element's laid-out size depends on the decoded image: the
// replaced sizing algorithm follows the intrinsic dimensions unless both
// axes are definite (CSS size or width/height attributes).  Background-image
// hosts and <canvas> never derive their box from the content.
bool LayoutSizeDependsOnImage(const dom::Element& element, const style::StyleEngine& styles)
{
  const std::string_view tag = element.tag_name();
  if (tag != "img" && tag != "video") {
    return false;
  }
  const style::ComputedStyle& style = styles.StyleFor(element);
  if (style.width.has_value() && style.height.has_value()) {
    return false;
  }
  if (ParseDimensionAttribute(element, "width").has_value() &&
      ParseDimensionAttribute(element, "height").has_value()) {
    return false;
  }
  return true;
}

bool IsReplacedMediaElement(const dom::Element& element)
{
  const std::string_view tag = element.tag_name();
  return tag == "img" || tag == "video" || tag == "canvas";
}

// Patches the image pointers the painter reads when a size-stable element
// receives its decoded pixels.  Rebuilding the whole layout tree for that
// costs hundreds of milliseconds on real pages (measured ~600 ms on
// bilibili) and used to run once per lazily-loaded image, which is what made
// scrolling freeze; the box geometry cannot change here, so the tree stays.
void UpdateAttachedImageInTree(layout::LayoutBox& box,
                               const dom::Element& element,
                               const image::Image* image,
                               bool replaced)
{
  if (box.element == &element) {
    if (replaced) {
      box.image = image;
    } else {
      box.background_image = image;
    }
  }
  for (layout::Line& line : box.lines) {
    for (layout::InlineBox& inline_box : line.boxes) {
      if (inline_box.element == &element && replaced) {
        inline_box.image = image;
      }
      if (inline_box.block_box != nullptr) {
        UpdateAttachedImageInTree(*inline_box.block_box, element, image, replaced);
      }
    }
  }
  for (auto& child : box.children) {
    UpdateAttachedImageInTree(*child, element, image, replaced);
  }
  for (auto& child : box.positioned_children) {
    UpdateAttachedImageInTree(*child, element, image, replaced);
  }
  for (auto& f : box.floats) {
    UpdateAttachedImageInTree(*f, element, image, replaced);
  }
}

// One laid-out inline <svg> occurrence: the element and the used content-box
// size its bitmap must be rasterized at.
struct InlineSvgHit
{
  const dom::Element* element = nullptr;
  float width = 0;
  float height = 0;
};

void CollectInlineSvgHits(const layout::LayoutBox& box, std::vector<InlineSvgHit>& hits)
{
  if (box.element != nullptr && box.element->tag_name() == "svg") {
    const float w = box.content_width();
    const float h = box.content_height();
    if (w > 0 && h > 0) {
      hits.push_back({box.element, w, h});
    }
  }
  for (const layout::Line& line : box.lines) {
    for (const layout::InlineBox& inline_box : line.boxes) {
      if (inline_box.element != nullptr && inline_box.element->tag_name() == "svg" &&
          inline_box.block_box == nullptr && inline_box.width > 0 && inline_box.height > 0) {
        hits.push_back({inline_box.element, inline_box.width, inline_box.height});
      }
      if (inline_box.block_box != nullptr) {
        CollectInlineSvgHits(*inline_box.block_box, hits);
      }
    }
  }
  for (const auto& child : box.children) {
    CollectInlineSvgHits(*child, hits);
  }
  for (const auto& child : box.positioned_children) {
    CollectInlineSvgHits(*child, hits);
  }
  for (const auto& f : box.floats) {
    CollectInlineSvgHits(*f, hits);
  }
}

// The computed `color` of an SVG element as #RRGGBB (see inline_svg.cpp).
std::string SvgColorHex(const style::StyleEngine& styles, const dom::Element& element)
{
  static constexpr css::Color kDefault{0, 0, 0, 255};
  const css::Color color = styles.StyleFor(element).color.value_or(kDefault);
  char buffer[8];
  std::snprintf(buffer,
                sizeof(buffer),
                "#%02X%02X%02X",
                static_cast<unsigned>(color.r),
                static_cast<unsigned>(color.g),
                static_cast<unsigned>(color.b));
  return std::string(buffer);
}

// Highest bottom edge of a laid-out subtree (the scrollable overflow region,
// CSS Overflow 3, simplified).  A page whose body fixes `height:100%` still
// scrolls to its overflowing content in real browsers, so the document height
// must look past the root box's own height (Gitea pages were clipped at the
// viewport).
//
// All box and inline coordinates are absolute (viewport/document space -- see
// layout.cpp: runs and translated inline-block subtrees keep global
// coordinates).  Adding an inline block's offset again when recursing into its
// block box double-counted it: on baidu.com the footer's nested inline blocks
// produced a content height of 2075 for content that ends at 841, so the
// screenshot was two thirds blank.
void AccumulateContentBottom(const layout::LayoutBox& box, float& bottom)
{
  bottom = std::max(bottom, box.y + box.height);
  for (const layout::Line& line : box.lines) {
    for (const layout::InlineBox& inline_box : line.boxes) {
      bottom = std::max(bottom, inline_box.y + inline_box.height);
      if (inline_box.block_box != nullptr) {
        AccumulateContentBottom(*inline_box.block_box, bottom);
      }
    }
  }
  for (const auto& child : box.children) {
    AccumulateContentBottom(*child, bottom);
  }
  for (const auto& child : box.positioned_children) {
    AccumulateContentBottom(*child, bottom);
  }
  for (const auto& f : box.floats) {
    AccumulateContentBottom(*f, bottom);
  }
}

} // namespace

void Page::RasterizeInlineSvgImagesLocked()
{
  if (root_ == nullptr || document_ == nullptr) {
    return;
  }
  std::vector<InlineSvgHit> hits;
  CollectInlineSvgHits(*root_, hits);
  bool attached = false;
  for (const InlineSvgHit& hit : hits) {
    const std::string color = SvgColorHex(styles_, *hit.element);
    const auto cached = inline_svg_rasters_.find(hit.element);
    if (cached != inline_svg_rasters_.end() && cached->second.width == hit.width &&
        cached->second.height == hit.height && cached->second.color == color) {
      continue; // the attached bitmap (or the recorded failure) still matches
    }
    Page::InlineSvgRaster raster;
    raster.width = hit.width;
    raster.height = hit.height;
    raster.color = color;
    // Nothing to draw (an <svg> holding only <defs>-style bookkeeping): no
    // bitmap, and no retry until the box or the color changes.
    bool has_element_child = false;
    for (const dom::Node* child : hit.element->ChildNodes()) {
      if (child->node_type() == dom::NodeType::kElement) {
        has_element_child = true;
        break;
      }
    }
    if (has_element_child) {
      // CSS pixels, clamped to the rasterizer's dimension limit.
      const float w = std::min(hit.width, 4096.0f);
      const float h = std::min(hit.height, 4096.0f);
      const std::string markup = SerializeInlineSvg(*hit.element, styles_, w, h);
      const auto decoded = image::DecodeSvg(markup, MakeSvgTextShaper());
      if (decoded.has_value() && !decoded.value().empty()) {
        images_[hit.element] = decoded.value();
        UpdateAttachedImageInTree(*root_,
                                  *hit.element,
                                  &images_.find(hit.element)->second,
                                  /*replaced=*/true);
        raster.ok = true;
        attached = true;
      }
    }
    inline_svg_rasters_[hit.element] = std::move(raster);
  }
  if (attached) {
    display_list_.reset();
  }
}

void Page::SetElementImage(const dom::Element* element,
                           image::Image image,
                           std::shared_ptr<image::GifAnimation> animation)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (element == nullptr || document_ == nullptr) {
    return;
  }
  std::vector<const dom::Node*> stack{document_.get()};
  bool belongs_to_document = false;
  while (!stack.empty()) {
    const dom::Node* node = stack.back();
    stack.pop_back();
    if (node == element) {
      belongs_to_document = true;
      break;
    }
    for (const dom::Node* child : node->ChildNodes()) {
      stack.push_back(child);
    }
  }
  if (!belongs_to_document) {
    return;
  }
  images_[element] = std::move(image);
  if (animation != nullptr && animation->frames.size() > 1) {
    animation_states_[element] = ImageAnimationState{std::move(animation), NowMs(), 0, 0, false};
  } else {
    animation_states_.erase(element);
  }
  video_states_.erase(element); // a static image replaces any video frame
  const image::Image* stored = &images_.find(element)->second;
  if (LayoutSizeDependsOnImage(*element, styles_)) {
    root_.reset(); // the replaced box's intrinsic size may have changed
    InvalidateLayout();
  } else if (root_ != nullptr) {
    UpdateAttachedImageInTree(*root_, *element, stored, IsReplacedMediaElement(*element));
  }
  display_list_.reset();
  pending_image_events_.emplace_back(element, true); // <img> load event, see below
  BumpVersion();
}

void Page::SetElementImages(const std::vector<const dom::Element*>& elements,
                            const image::Image& image,
                            std::shared_ptr<image::GifAnimation> animation)
{
  SetElementImagesMoving(
      std::vector<const dom::Element*>(elements), image::Image(image), std::move(animation));
}

void Page::SetElementImagesMoving(std::vector<const dom::Element*> elements,
                                  image::Image&& image,
                                  std::shared_ptr<image::GifAnimation> animation)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (document_ == nullptr || elements.empty()) {
    return;
  }

  std::unordered_set<const dom::Element*> alive;
  std::vector<const dom::Node*> stack{document_.get()};
  while (!stack.empty()) {
    const dom::Node* node = stack.back();
    stack.pop_back();
    if (node->node_type() == dom::NodeType::kElement) {
      alive.insert(static_cast<const dom::Element*>(node));
    }
    for (const dom::Node* child : node->ChildNodes()) {
      stack.push_back(child);
    }
  }

  // Resolve the element list first so the last live target can take ownership
  // of the pixels instead of copying them once more.
  std::vector<const dom::Element*> targets;
  targets.reserve(elements.size());
  for (const dom::Element* element : elements) {
    if (element != nullptr && alive.find(element) != alive.end()) {
      targets.push_back(element);
    }
  }
  bool attached = false;
  bool layout_affected = false;
  std::vector<std::pair<const dom::Element*, bool>> in_place;
  for (std::size_t index = 0; index < targets.size(); ++index) {
    const dom::Element* element = targets[index];
    if (index + 1 == targets.size()) {
      images_[element] = std::move(image); // last target: no copy
    } else {
      images_[element] = image;
    }
    if (animation != nullptr && animation->frames.size() > 1) {
      animation_states_[element] = ImageAnimationState{animation, NowMs(), 0, 0, false};
    } else {
      animation_states_.erase(element);
    }
    video_states_.erase(element);
    if (LayoutSizeDependsOnImage(*element, styles_)) {
      layout_affected = true;
    } else {
      in_place.emplace_back(element, IsReplacedMediaElement(*element));
    }
    pending_image_events_.emplace_back(element, true);
    attached = true;
  }
  if (!attached) {
    return;
  }
  if (layout_affected) {
    root_.reset(); // an intrinsic-sized replaced box may have a new size
    InvalidateLayout();
  } else if (root_ != nullptr) {
    for (const auto& [element, replaced] : in_place) {
      UpdateAttachedImageInTree(*root_, *element, &images_.find(element)->second, replaced);
    }
  }
  display_list_.reset();
  BumpVersion();
}

void Page::NoteImageLoadFailed(const dom::Element* element)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (element == nullptr || document_ == nullptr) {
    return;
  }
  pending_image_events_.emplace_back(element, false);
}

std::vector<std::pair<const dom::Element*, bool>> Page::TakePendingImageEvents()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::vector<std::pair<const dom::Element*, bool>> events;
  events.swap(pending_image_events_);
  return events;
}

bool Page::ContainsElement(const dom::Element* element) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (element == nullptr || document_ == nullptr) {
    return false;
  }
  std::vector<const dom::Node*> stack{document_.get()};
  while (!stack.empty()) {
    const dom::Node* node = stack.back();
    stack.pop_back();
    if (node == element) {
      return true;
    }
    for (const dom::Node* child : node->ChildNodes()) {
      stack.push_back(child);
    }
  }
  return false;
}

void Page::FillCanvasRect(const dom::Element& element,
                          double x,
                          double y,
                          double width,
                          double height,
                          std::array<std::uint8_t, 4> color)
{
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height) ||
      width == 0 || height == 0) {
    return;
  }
  if (width < 0) {
    x += width;
    width = -width;
  }
  if (height < 0) {
    y += height;
    height = -height;
  }

  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto [entry, inserted] = images_.try_emplace(&element);
  image::Image& canvas = entry->second;
  if (inserted || canvas.width != 300 || canvas.height != 150 ||
      canvas.rgba.size() != 300U * 150U * 4U) {
    canvas.width = 300;
    canvas.height = 150;
    canvas.rgba.assign(300U * 150U * 4U, 0);
    root_.reset();
    InvalidateLayout();
  }

  const int left = std::clamp(static_cast<int>(std::floor(x)), 0, canvas.width);
  const int top = std::clamp(static_cast<int>(std::floor(y)), 0, canvas.height);
  const int right = std::clamp(static_cast<int>(std::ceil(x + width)), 0, canvas.width);
  const int bottom = std::clamp(static_cast<int>(std::ceil(y + height)), 0, canvas.height);
  if (left >= right || top >= bottom) {
    return;
  }

  const unsigned source_alpha = color[3];
  for (int pixel_y = top; pixel_y < bottom; ++pixel_y) {
    for (int pixel_x = left; pixel_x < right; ++pixel_x) {
      const std::size_t offset =
          (static_cast<std::size_t>(pixel_y) * static_cast<std::size_t>(canvas.width) +
           static_cast<std::size_t>(pixel_x)) *
          4;
      const unsigned destination_alpha = canvas.rgba[offset + 3];
      const unsigned output_alpha =
          source_alpha + (destination_alpha * (255U - source_alpha) + 127U) / 255U;
      for (std::size_t channel = 0; channel < 3; ++channel) {
        if (output_alpha == 0) {
          canvas.rgba[offset + channel] = 0;
          continue;
        }
        const unsigned premultiplied = static_cast<unsigned>(color[channel]) * source_alpha * 255U +
                                       static_cast<unsigned>(canvas.rgba[offset + channel]) *
                                           destination_alpha * (255U - source_alpha);
        canvas.rgba[offset + channel] = static_cast<std::uint8_t>(
            (premultiplied + output_alpha * 127U) / (output_alpha * 255U));
      }
      canvas.rgba[offset + 3] = static_cast<std::uint8_t>(output_alpha);
    }
  }
  display_list_.reset();
  BumpVersion();
}

bool Page::HasWebFont(const std::string& key) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return loaded_webfont_keys_.count(key) != 0;
}

bool Page::ClaimWebFont(const std::string& key)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return attempted_webfont_keys_.insert(key).second;
}

bool Page::LoadWebFont(const std::string& family,
                       int weight,
                       bool italic,
                       const std::string& key,
                       std::vector<uint8_t> data)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  // Dedup: the post-script stylesheet pass re-runs FetchWebFonts with the
  // same declarations; re-registering would clear the font selector cache
  // and force a full re-layout for nothing.
  if (!loaded_webfont_keys_.insert(key).second) {
    return true;
  }
  const graphics::FontFace* face =
      fonts_.RegisterWebFont(family, weight, italic, key, std::move(data));
  if (face == nullptr) {
    loaded_webfont_keys_.erase(key);
    return false;
  }
  root_.reset(); // text metrics may change everywhere
  InvalidateLayout();
  display_list_.reset();
  BumpVersion();
  return true;
}

void Page::SetElementVideo(const dom::Element* element,
                           image::Image first_frame,
                           VideoStrip strip,
                           bool autoplay)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (element == nullptr || document_ == nullptr || strip.frames == nullptr ||
      strip.frames->empty()) {
    return;
  }
  std::vector<const dom::Node*> stack{document_.get()};
  bool belongs_to_document = false;
  while (!stack.empty()) {
    const dom::Node* node = stack.back();
    stack.pop_back();
    if (node == element) {
      belongs_to_document = true;
      break;
    }
    for (const dom::Node* child : node->ChildNodes()) {
      stack.push_back(child);
    }
  }
  if (!belongs_to_document) {
    return;
  }
  images_[element] = std::move(first_frame);
  animation_states_.erase(element);
  VideoAnimationState state;
  state.frames = std::move(strip.frames);
  state.frame_rate = strip.frame_rate > 0 ? strip.frame_rate : 24.0;
  state.loop = strip.loop;
  state.autoplay = autoplay;
  video_states_[element] = std::move(state);
  root_.reset();
  InvalidateLayout();
  display_list_.reset();
  BumpVersion();
}

void Page::PlayVideo(const dom::Element& element)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const auto it = video_states_.find(&element);
  if (it == video_states_.end() || it->second.playing) {
    return;
  }
  VideoAnimationState& state = it->second;
  state.playing = true;
  // Resume from the frozen media clock (paused time or the seek target) so
  // that pause/play round-trips keep sub-frame progress.
  state.start_ms = NowMs() - state.paused_time * 1000.0;
  display_list_.reset();
  BumpVersion();
}

void Page::PauseVideo(const dom::Element& element)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const auto it = video_states_.find(&element);
  if (it == video_states_.end() || !it->second.playing) {
    return;
  }
  VideoAnimationState& state = it->second;
  state.playing = false;
  // Freeze the actual media clock (not the snapped frame time) so that
  // pause/play round-trips preserve sub-frame progress.
  state.paused_time = state.frame_rate > 0 ? (NowMs() - state.start_ms) / 1000.0 : 0.0;
}

void Page::SeekVideo(const dom::Element& element, double seconds)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const auto it = video_states_.find(&element);
  if (it == video_states_.end() || it->second.frames == nullptr || it->second.frame_rate <= 0) {
    return;
  }
  VideoAnimationState& state = it->second;
  const std::size_t count = state.frames->size();
  const double total = static_cast<double>(count) / state.frame_rate;
  const double clamped = std::clamp(seconds, 0.0, total > 0 ? total : 0.0);
  state.frame = static_cast<std::size_t>(clamped * state.frame_rate);
  if (state.frame >= count) {
    state.frame = count - 1;
  }
  state.start_ms = NowMs() - clamped * 1000.0;
  state.paused_time = clamped;
  const auto image_it = images_.find(&element);
  if (image_it != images_.end()) {
    const image::Image& frame_image = (*state.frames)[state.frame];
    if (image_it->second.rgba.size() == frame_image.rgba.size()) {
      std::memcpy(image_it->second.rgba.data(), frame_image.rgba.data(), frame_image.rgba.size());
    }
  }
  display_list_.reset();
  BumpVersion();
}

bool Page::IsVideoPlaying(const dom::Element& element) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const auto it = video_states_.find(&element);
  return it != video_states_.end() && it->second.playing;
}

std::optional<double> Page::VideoDuration(const dom::Element& element) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const auto it = video_states_.find(&element);
  if (it == video_states_.end() || it->second.frames == nullptr || it->second.frame_rate <= 0) {
    return std::nullopt;
  }
  return static_cast<double>(it->second.frames->size()) / it->second.frame_rate;
}

std::optional<double> Page::VideoCurrentTime(const dom::Element& element) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const auto it = video_states_.find(&element);
  if (it == video_states_.end() || it->second.frame_rate <= 0) {
    return std::nullopt;
  }
  const VideoAnimationState& state = it->second;
  if (state.playing) {
    return (NowMs() - state.start_ms) / 1000.0;
  }
  return state.paused_time;
}

bool Page::AdvanceAnimations()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const bool has_images = !animation_states_.empty();
  const bool has_videos = !video_states_.empty();
  if (!has_images && !has_videos) {
    return false;
  }
  const double now_ms = NowMs();
  bool changed = false;
  for (auto& [element, state] : animation_states_) {
    if (state.finished || state.animation == nullptr || state.animation->frames.size() < 2) {
      continue;
    }
    // The schedule itself lives in the image module so that a directly
    // navigated GIF (browser) plays exactly the same way.
    if (!image::AdvanceGifFrame(
            *state.animation, now_ms - state.start_ms, state.frame, state.loops, state.finished)) {
      continue;
    }
    // Overwrite the displayed image in place: the display list holds a raw
    // pointer to images_[element], so its storage must not be reallocated
    // (all frames share the canvas size; a size guard keeps this safe).
    const image::GifFrame& current = state.animation->frames[state.frame];
    const auto image_it = images_.find(element);
    if (image_it != images_.end() && image_it->second.rgba.size() == current.rgba.size()) {
      std::memcpy(image_it->second.rgba.data(), current.rgba.data(), current.rgba.size());
      display_list_.reset();
      BumpVersion();
      changed = true;
    }
  }
  // Videos: autoplay starts on the first tick; while playing, pick the frame
  // for the elapsed time (looping when <video loop>, ending on the last
  // frame otherwise).  Frames overwrite the displayed image in place.
  for (auto& [element, state] : video_states_) {
    if (!state.playing && state.autoplay) {
      state.playing = true;
      state.start_ms = now_ms;
    }
    if (!state.playing || state.frames == nullptr || state.frames->size() < 2 ||
        state.frame_rate <= 0) {
      continue;
    }
    const std::size_t count = state.frames->size();
    const double elapsed = now_ms - state.start_ms;
    double position = elapsed / 1000.0 * state.frame_rate;
    if (position < 0) {
      position = 0;
    }
    std::size_t f = static_cast<std::size_t>(position);
    if (f >= count) {
      if (state.loop) {
        f = f % count;
        // Rewind the clock so the loop phase stays accurate.
        state.start_ms = now_ms - (position - static_cast<double>(f)) / state.frame_rate * 1000.0;
      } else {
        f = count - 1;
        state.playing = false;
        state.paused_time = static_cast<double>(f) / state.frame_rate;
      }
    }
    if (f == state.frame) {
      continue;
    }
    state.frame = f;
    const auto image_it = images_.find(element);
    const image::Image& frame_image = (*state.frames)[f];
    if (image_it != images_.end() && image_it->second.rgba.size() == frame_image.rgba.size()) {
      std::memcpy(image_it->second.rgba.data(), frame_image.rgba.data(), frame_image.rgba.size());
      display_list_.reset();
      BumpVersion();
      changed = true;
    }
  }
  return changed;
}

// NOTE: called only from LayoutEngine while Layout() holds the mutex, so this
// must not lock again (would deadlock).
const image::Image* Page::Find(const dom::Element& element) const
{
  const auto it = images_.find(&element);
  return it != images_.end() ? &it->second : nullptr;
}

const paint::DisplayList& Page::EnsureDisplayList() const
{
  if (!display_list_.has_value() || display_list_version_ != version_) {
    const paint::Painter painter(root_.get());
    display_list_ = painter.Paint();
    display_list_->Scale(frame_scale());
    display_list_version_ = version_;
  }
  return *display_list_;
}

paint::Rasterizer
Page::Rasterize(int width, int height, float y_offset, base::ThreadPool* pool) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  paint::Rasterizer image(width, height);
  image.SetFontRegistry(&fonts_);
  image.Clear(CanvasBackgroundColor());
  if (root_ == nullptr) {
    return image;
  }
  const paint::DisplayList& list = EnsureDisplayList();
  image.SetScrollOffset(y_offset);
  viewport_scroll_y_ = y_offset;
  if (pool != nullptr) {
    image.RasterizeParallel(list, *pool);
  } else {
    image.Rasterize(list);
  }
  return image;
}

void Page::RasterizeFull(paint::Rasterizer& raster, float y_offset, base::ThreadPool* pool) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  raster.SetFontRegistry(&fonts_);
  raster.Clear(CanvasBackgroundColor());
  if (root_ == nullptr) {
    return;
  }
  const paint::DisplayList& list = EnsureDisplayList();
  raster.SetScrollOffset(y_offset);
  viewport_scroll_y_ = y_offset;
  if (pool != nullptr) {
    raster.RasterizeParallel(list, *pool);
  } else {
    raster.Rasterize(list);
  }
}

void Page::RasterizeInto(paint::Rasterizer& raster,
                         int band_y0,
                         int band_y1,
                         float y_offset,
                         base::ThreadPool* pool) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  // Clear first: without a layout tree the band must still show the canvas
  // background, exactly like a full-page Rasterize() of the same page (the
  // band-by-band screenshot path relies on this for empty documents).
  const css::Color background = CanvasBackgroundColor();
  raster.ClearBand(band_y0, band_y1, background);
  if (root_ == nullptr) {
    return;
  }
  // Set the font registry here too: the GUI reuses one rasterizer it already
  // configured, but the banded screenshot path hands in a fresh band buffer,
  // and without this the text would silently fall back to the 8x8 bitmap
  // font instead of matching a full-page rasterization.
  raster.SetFontRegistry(&fonts_);
  raster.SetVisibleBand(band_y0, band_y1);
  raster.SetScrollOffset(y_offset);
  viewport_scroll_y_ = y_offset;
  const paint::DisplayList& list = EnsureDisplayList();
  if (pool != nullptr) {
    // Parallel path: RasterizeParallel honours the visible band set above, so
    // only rows [band_y0, band_y1) are written and the result matches the
    // serial band byte for byte.
    raster.RasterizeParallel(list, *pool);
  } else {
    raster.Rasterize(list);
  }
  raster.ResetVisibleBand();
}

std::uint64_t Page::layout_version() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return version_;
}

std::uint64_t Page::DocumentVersion() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return document_version_;
}

bool Page::HasLayout() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return root_ != nullptr;
}

css::Color Page::CanvasBackgroundColor() const
{
  const dom::Element* html = document_ != nullptr ? document_->document_element() : nullptr;
  if (html != nullptr) {
    const style::ComputedStyle& html_style = styles_.StyleFor(*html);
    if (html_style.background_color.has_value()) {
      return html_style.background_color.value();
    }
    // CSS background propagation (HTML spec, canvas background): when <html>
    // has no background, a <body> background paints the whole canvas.
    for (const dom::Node* child : html->ChildNodes()) {
      if (child->node_type() != dom::NodeType::kElement) {
        continue;
      }
      const auto* element = static_cast<const dom::Element*>(child);
      if (element->tag_name() != "body") {
        continue;
      }
      const style::ComputedStyle& body_style = styles_.StyleFor(*element);
      if (body_style.background_color.has_value()) {
        return body_style.background_color.value();
      }
      break;
    }
  }
  return css::Color{255, 255, 255, 255};
}

float Page::ContentHeight() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (root_ == nullptr) {
    return 0;
  }
  // The scrollable region is the tallest laid-out bottom edge, not just the
  // root box: a fixed-height body (height:100%) clips its overflowing
  // content in the box tree, but browsers still scroll to it.
  float bottom = root_->height;
  AccumulateContentBottom(*root_, bottom);
  return bottom * frame_scale();
}

const dom::Element* Page::ElementAt(float x, float y) const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (root_ == nullptr) {
    return nullptr;
  }
  return renderer::ElementAt(
      *root_, x / frame_scale(), y / frame_scale(), viewport_scroll_y_, false, styles_);
}

std::optional<ElementGeometry> Page::ElementBoxGeometry(const dom::Element& element)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (document_ == nullptr) {
    return std::nullopt;
  }
  if (root_ == nullptr) {
    // No layout yet (e.g. page scripts run before the UI lays out): build one
    // at the last viewport size so geometry queries have real values.  The
    // fallback height must be non-zero: viewport_height_ drives vh units,
    // innerHeight and the IntersectionObserver viewport band, and a zero here
    // poisons all of them for the rest of the document's life (HasLayout()
    // then keeps the first real layout pass from ever replacing it).
    LayoutLocked(viewport_width_ > 0 ? viewport_width_ : 800,
                 viewport_height_ > 0 ? viewport_height_ : 600);
  }
  if (root_ == nullptr) {
    return std::nullopt;
  }
  // An element with its own layout box: report the box geometry directly.
  if (const layout::LayoutBox* box = FindElementBox(*root_, &element)) {
    ElementGeometry g;
    g.x = box->x * frame_scale();
    // A fixed box is laid out at its scroll-0 viewport position; report it in
    // the document coordinates the rest of this API uses by adding the scroll
    // offset it is pinned against.
    const float fixed_scroll =
        box->style.position == style::Position::kFixed ? viewport_scroll_y_ : 0.0f;
    g.y = (box->y + fixed_scroll) * frame_scale();
    g.width = box->width * frame_scale();
    g.height = box->height * frame_scale();
    g.border_top = box->border_top * frame_scale();
    g.border_left = box->border_left * frame_scale();
    g.client_width =
        std::max(0.0f, box->width - box->border_left - box->border_right) * frame_scale();
    g.client_height =
        std::max(0.0f, box->height - box->border_top - box->border_bottom) * frame_scale();
    return g;
  }
  // Inline text and replaced elements without their own box: aggregate their
  // fragments (no borders, so the padding box equals the border box).
  float min_x = 0;
  float min_y = 0;
  float max_right = 0;
  float max_bottom = 0;
  if (CollectFragmentRect(*root_, &element, min_x, min_y, max_right, max_bottom)) {
    ElementGeometry g;
    g.x = min_x * frame_scale();
    g.y = min_y * frame_scale();
    g.width = (max_right - min_x) * frame_scale();
    g.height = (max_bottom - min_y) * frame_scale();
    g.client_width = g.width;
    g.client_height = g.height;
    return g;
  }
  return std::nullopt;
}

std::string Page::DumpDom() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return document_ != nullptr ? document_->ToString() : std::string();
}

std::string Page::DumpLayoutTree() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::string out;
  struct Printer
  {
    std::string& out;
    void Print(const layout::LayoutBox& box, int depth)
    {
      out.append(static_cast<std::size_t>(depth) * 2, ' ');
      out += '<';
      out += box.element != nullptr ? box.element->tag_name() : "anonymous";
      out += "> [";
      out += std::to_string(static_cast<int>(box.x));
      out += ",";
      out += std::to_string(static_cast<int>(box.y));
      out += " ";
      out += std::to_string(static_cast<int>(box.width));
      out += "x";
      out += std::to_string(static_cast<int>(box.height));
      out += "]";
      if (!box.lines.empty()) {
        out += " lines=";
        out += std::to_string(box.lines.size());
      }
      out += "\n";
      for (const auto& child : box.children) {
        Print(*child, depth + 1);
      }
    }
  };
  if (root_ != nullptr) {
    Printer printer{out};
    printer.Print(*root_, 0);
  }
  return out;
}

} // namespace neko::renderer
