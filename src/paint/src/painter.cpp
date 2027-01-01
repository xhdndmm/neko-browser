#include "neko/paint/painter.h"

#include "neko/html/gauge.h"
#include "neko/image/image.h"
#include "neko/paint/display_list.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

namespace neko::paint {
namespace {

// Native button palette: an approximation of the platform buttonface look
// (the engine has no platform widget rendering).
constexpr css::Color kButtonFace{0xec, 0xec, 0xec, 255};
constexpr css::Color kButtonBorderLight{0xff, 0xff, 0xff, 255};
constexpr css::Color kButtonBorderDark{0x8a, 0x8a, 0x8a, 255};

// True when |box| must be painted with the native button appearance
// (CSS-UI-4 §7.2 + WHATWG rendering §15.5.4): appearance:auto gives the
// <button> element its native look; appearance:button forces one on any
// element; appearance:none disables it so author background/border apply.
bool HasNativeButtonAppearance(const layout::LayoutBox& box)
{
  if (box.style.appearance == style::Appearance::kButton) {
    return true;
  }
  if (box.style.appearance == style::Appearance::kAuto) {
    return box.element != nullptr && box.element->tag_name() == "button";
  }
  return false;
}

// Resolves the border-radius against the box width (a percentage is relative
// to the box's dimensions; a single-radius model uses the width for both
// axes, which is exact for squares and a documented approximation otherwise).
float ResolveBorderRadius(const style::SizeSpec& spec, float box_width)
{
  if (spec.percent) {
    return box_width * spec.value / 100.0f;
  }
  return spec.value;
}

// Native widget innards (WHATWG §15.5, paint layer "Wave 2"): the checkbox
// tick, the radio dot and the drop-down arrow, drawn over the control's
// chrome.  The marks are built from axis-aligned fills (plus one rounded
// fill for the dot) so they are deterministic across fonts and platforms --
// no glyph or platform widget is involved.  A disabled control draws them in
// gray.  Still NOT IMPLEMENTED: the range slider track/thumb and the colour
// well's swatch (the range and colour-well value text itself comes from the
// layout text run).
void PaintWidget(const layout::LayoutBox& box, DisplayList& list)
{
  const css::Color ink = box.form_control_disabled ? css::Color{0x80, 0x80, 0x80, 255}
                                                   : css::Color{0x00, 0x00, 0x00, 255};
  // Widget marks snap to whole pixels: an inline-block origin is fractional
  // (baseline alignment), and the rasterizer fills integer spans -- an
  // un-snapped 1px row would expand into two rows and blur the mark.
  const auto snap = [](float v) { return std::round(v); };
  switch (box.form_control) {
  case layout::FormControlKind::kCheckbox: {
    if (!box.form_control_checked) {
      break;
    }
    // The tick as a literal 9x9 bitmap (the classic checkmark), one draw
    // command per ink run, centred in the content box.  Literal bitmaps stay
    // exact at any DPR and any content size.
    static constexpr const char* kTick[9] = {
        ".........",
        "......###",
        ".....###.",
        ".##..##..",
        "..####...",
        "...##....",
        ".........",
        ".........",
        ".........",
    };
    const float ox = snap(box.content_x() + (box.content_width() - 9.0f) / 2.0f);
    const float oy = snap(box.content_y() + (box.content_height() - 9.0f) / 2.0f);
    for (int row = 0; row < 9; ++row) {
      for (int col = 0; col < 9;) {
        if (kTick[row][col] != '#') {
          ++col;
          continue;
        }
        int run = 1;
        while (col + run < 9 && kTick[row][col + run] == '#') {
          ++run;
        }
        list.FillRect(ox + static_cast<float>(col),
                      oy + static_cast<float>(row),
                      static_cast<float>(run),
                      1,
                      ink);
        col += run;
      }
    }
    break;
  }
  case layout::FormControlKind::kRadio: {
    if (!box.form_control_checked) {
      break;
    }
    // The dot as a literal 7x7 circle bitmap, centred in the content box.
    static constexpr const char* kDot[7] = {
        "..###..",
        ".#####.",
        "#######",
        "#######",
        "#######",
        ".#####.",
        "..###..",
    };
    const float ox = snap(box.content_x() + (box.content_width() - 7.0f) / 2.0f);
    const float oy = snap(box.content_y() + (box.content_height() - 7.0f) / 2.0f);
    for (int row = 0; row < 7; ++row) {
      for (int col = 0; col < 7;) {
        if (kDot[row][col] != '#') {
          ++col;
          continue;
        }
        int run = 1;
        while (col + run < 7 && kDot[row][col + run] == '#') {
          ++run;
        }
        list.FillRect(ox + static_cast<float>(col),
                      oy + static_cast<float>(row),
                      static_cast<float>(run),
                      1,
                      ink);
        col += run;
      }
    }
    break;
  }
  case layout::FormControlKind::kSelect: {
    // A small downward triangle near the trailing edge: stacked shrinking
    // rows (the classic 7x4 stepped arrow).
    const float right = snap(box.x + box.width - box.border_right - box.padding_right - 3.0f);
    const float top = snap(box.y + (box.height - 4.0f) / 2.0f);
    for (int row = 0; row < 4; ++row) {
      const float w = 7.0f - 2.0f * static_cast<float>(row);
      list.FillRect(right - w, top + static_cast<float>(row), w, 1, ink);
    }
    break;
  }
  default:
    break;
  }
}

// Disclosure triangle of a <details> summary (WHATWG HTML §4.11.1).  The
// marker gutter was reserved by layout (summary padding-left); the triangle is
// built from one axis-aligned fill per row so it rasterizes deterministically,
// independent of fonts and platforms -- the browser UA's ::marker glyph is not
// used.  Collapsed points right (4x7), open points down (7x4); both are
// pixel-snapped and centred on the summary's first line.
void PaintDetailsMarker(const layout::LayoutBox& box, DisplayList& list)
{
  const css::Color ink = box.style.color.value_or(css::Color{0, 0, 0, 255});
  const auto snap = [](float v) { return std::round(v); };
  const float line_height = !box.lines.empty() ? box.lines.front().height : box.style.line_height;
  const float gap = 16.0f; // keep in sync with kDisclosureMarkerGap in layout.cpp
  const float center_x = box.content_x() - gap / 2.0f;
  const int rows = box.details_open ? 4 : 7;
  const float width = static_cast<float>(box.details_open ? 7 : 4);
  const float left = snap(center_x - width / 2.0f);
  const float top = snap(box.content_y() + (line_height - static_cast<float>(rows)) / 2.0f);
  for (int row = 0; row < rows; ++row) {
    // Collapsed: 1,2,3,4,3,2,1 wide.  Open: 7,5,3,1 wide.
    const float run = box.details_open ? 7.0f - 2.0f * static_cast<float>(row)
                                       : static_cast<float>(row < 4 ? row + 1 : 7 - row);
    const float run_left = box.details_open ? left + static_cast<float>(row) : left;
    list.FillRect(run_left, top + static_cast<float>(row), run, 1, ink);
  }
}

// <progress> / <meter> gauge painting (WHATWG HTML §15.5.14 / §15.5.15 leave
// the exact widget appearance to the UA).  The content box is a light track;
// a bar shows the current fraction: for <meter> it is coloured by the gauge
// region of the actual value (optimum green, suboptimal amber, poor red), for
// <progress> blue.  An indeterminate <progress> (no value attribute) paints a
// fixed 30% bar starting at a quarter of the track as a static stand-in for
// the browser's animated indicator.
void PaintGaugeBox(const dom::Element& element,
                   float x,
                   float y,
                   float width,
                   float height,
                   DisplayList& list)
{
  if (!(width > 0.0F) || !(height > 0.0F)) {
    return;
  }
  static constexpr css::Color kTrack{0xe0, 0xe0, 0xe0, 255};
  static constexpr css::Color kProgressFill{0x1a, 0x73, 0xe8, 255};
  static constexpr css::Color kOptimumFill{0x2e, 0x9d, 0x47, 255};
  static constexpr css::Color kSuboptimalFill{0xf0, 0xa0, 0x20, 255};
  static constexpr css::Color kPoorFill{0xd9, 0x30, 0x30, 255};
  list.FillRect(x, y, width, height, kTrack);
  const std::string_view tag = element.tag_name();
  if (tag == "progress") {
    const html::ProgressState state = html::ComputeProgressState(element);
    if (state.indeterminate) {
      list.FillRect(x + width * 0.25F, y, width * 0.3F, height, kProgressFill);
      return;
    }
    const float fraction =
        std::clamp(static_cast<float>(state.value / state.max), 0.0F, 1.0F);
    if (fraction > 0.0F) {
      list.FillRect(x, y, width * fraction, height, kProgressFill);
    }
    return;
  }
  if (tag == "meter") {
    const html::MeterState state = html::ComputeMeterState(element);
    const double span = state.max - state.min;
    const float fraction = span > 0.0
                               ? std::clamp(static_cast<float>((state.value - state.min) / span),
                                            0.0F,
                                            1.0F)
                               : 0.0F;
    if (fraction <= 0.0F) {
      return;
    }
    css::Color fill = kOptimumFill;
    switch (html::MeterRegionFor(state)) {
    case html::MeterRegion::kOptimum:
      fill = kOptimumFill;
      break;
    case html::MeterRegion::kSuboptimal:
      fill = kSuboptimalFill;
      break;
    case html::MeterRegion::kPoor:
      fill = kPoorFill;
      break;
    }
    list.FillRect(x, y, width * fraction, height, fill);
  }
}

// Fills a box's border box with its background color, honouring border-radius.
void FillBackground(const layout::LayoutBox& box, css::Color color, DisplayList& list){
  if (box.style.border_radius.has_value()) {
    const float radius = ResolveBorderRadius(box.style.border_radius.value(), box.width);
    list.FillRoundRect(box.x, box.y, box.width, box.height, radius, color);
  } else {
    list.FillRect(box.x, box.y, box.width, box.height, color);
  }
}

// Paints every linear-gradient background layer, bottom-most first.  CSS
// background layers are declared top-first, so the vector is walked in
// reverse.  Each layer's background-clip box becomes its fill rect and the
// gradient line is sized over that rect (background-origin is not modelled;
// see ComputedStyle::LinearGradient).
void PaintBackgroundGradients(const layout::LayoutBox& box, DisplayList& list)
{
  const std::vector<style::LinearGradient>& gradients = box.style.background_gradients;
  if (gradients.empty()) {
    return;
  }
  const float base_radius = box.style.border_radius.has_value()
                                ? ResolveBorderRadius(box.style.border_radius.value(), box.width)
                                : 0.0F;
  for (auto it = gradients.rbegin(); it != gradients.rend(); ++it) {
    const style::LinearGradient& gradient = *it;
    float x = box.x;
    float y = box.y;
    float width = box.width;
    float height = box.height;
    float inset = 0.0F;
    switch (gradient.clip) {
    case style::LinearGradient::Clip::kBorderBox:
      break;
    case style::LinearGradient::Clip::kPaddingBox:
      x += box.border_left;
      y += box.border_top;
      width -= box.border_left + box.border_right;
      height -= box.border_top + box.border_bottom;
      inset = std::max({box.border_left, box.border_top, box.border_right, box.border_bottom});
      break;
    case style::LinearGradient::Clip::kContentBox:
      x = box.content_x();
      y = box.content_y();
      width = box.content_width();
      height = box.content_height();
      inset = std::max({box.border_left + box.padding_left,
                        box.border_top + box.padding_top,
                        box.border_right + box.padding_right,
                        box.border_bottom + box.padding_bottom});
      break;
    }
    if (width <= 0.0F || height <= 0.0F) {
      continue;
    }
    const float radius = std::max(0.0F, base_radius - inset);
    list.FillLinearGradient(x, y, width, height, radius, gradient.angle_deg, gradient.stops);
  }
}

// Out-of-flow painting model (simplified CSS 2.1 Appendix E), see painter.h.
//
} // namespace

// True for a box painted by the enclosing stacking context's unit pass rather
// than at its in-flow tree position: absolute/fixed boxes (out of flow) and a
// relative box with an explicit z-index (CSS 2.1 §9.9: it stays in flow for
// layout but takes part in the parent's z-order).  A relative box without
// z-index keeps painting at its tree position.
bool IsPositioned(const layout::LayoutBox& box)
{
  if (box.style.position == style::Position::kAbsolute ||
      box.style.position == style::Position::kFixed) {
    return true;
  }
  return box.style.position == style::Position::kRelative && box.style.z_index.has_value();
}

// True when |box| establishes a stacking context (CSS 2.1 §9.9): `opacity`
// below 1 (CSS Color 4 §3.2), or a positioned box with an explicit z-index.
// A z-index:auto positioned box establishes NONE — its positioned descendants
// roll up into the enclosing context's tiers, which is what keeps a deep
// dropdown sortable against the whole page.
bool CreatesStackingContext(const layout::LayoutBox& box)
{
  if (box.style.opacity < 1.0f) {
    return true;
  }
  return IsPositioned(box) && box.style.z_index.has_value();
}

DisplayList Painter::Paint() const
{
  DisplayList list;
  if (root_ == nullptr) {
    return list;
  }
  PaintContext(*root_, list);
  return list;
}

void Painter::PaintContext(const layout::LayoutBox& box, DisplayList& list) const
{
  // Group opacity (CSS Color 4 §3.2): everything this context paints --
  // including its positioned units -- is composited as ONE unit.  A
  // descendant's own opacity nests a smaller group inside.
  const bool grouped = box.style.opacity < 1.0f;
  if (grouped) {
    list.PushGroup(box.style.opacity);
  }

  const StackingOrder order(box);

  // E1: the context root's own decoration paints first (below even its
  // negative z-index children).  visibility: hidden suppresses it but keeps
  // the layout space; descendants that declare visibility: visible again
  // still paint (CSS 2.2 §11.2).
  if (box.style.visibility != style::Visibility::kHidden) {
    PaintBoxSelf(box, list);
  }

  // E2: negative z-index child contexts, ascending (stable).
  for (const layout::LayoutBox* unit : order.negative) {
    PaintUnit(*unit, list);
  }

  // E3-E5: the in-flow content of this context.
  PaintInFlowContent(box, list);

  // E6: z-index 0/auto units in tree order (positioned content sits above
  // all in-flow content of its context — a dropdown must not be covered by
  // the page content below its header); E7: positive z-index, ascending.
  for (const layout::LayoutBox* unit : order.zero) {
    PaintUnit(*unit, list);
  }
  for (const layout::LayoutBox* unit : order.positive) {
    PaintUnit(*unit, list);
  }

  if (grouped) {
    list.PopGroup();
  }
}

void Painter::PaintUnit(const layout::LayoutBox& box, DisplayList& list) const
{
  // A fixed subtree is viewport-pinned: the rasterizer suspends the scroll
  // shift between these markers (layout placed the box at its scroll-0
  // document position).
  const bool fixed = box.style.position == style::Position::kFixed;
  if (fixed) {
    list.PushFixed();
  }
  if (CreatesStackingContext(box)) {
    PaintContext(box, list);
  } else {
    // z-index:auto positioned box: no context of its own.  Its in-flow
    // content paints here; its positioned descendants were rolled into the
    // enclosing tiers by CollectUnits.
    if (box.style.visibility != style::Visibility::kHidden) {
      PaintBoxSelf(box, list);
    }
    PaintInFlowContent(box, list);
  }
  if (fixed) {
    list.PopFixed();
  }
}

void Painter::PaintInFlowNode(const layout::LayoutBox& box, DisplayList& list) const
{
  if (CreatesStackingContext(box)) {
    // An in-flow context root (opacity < 1) paints its context at its tree
    // position inside the in-flow content.
    PaintContext(box, list);
    return;
  }
  if (box.style.visibility != style::Visibility::kHidden) {
    PaintBoxSelf(box, list);
  }
  PaintInFlowContent(box, list);
}

void Painter::PaintInFlowContent(const layout::LayoutBox& box, DisplayList& list) const
{
  // overflow: hidden/auto/scroll clips the box's content (and its
  // descendants) to the padding box.  The box's own background/border paint
  // above the clip boundary and are NOT clipped.
  const bool clips = box.style.overflow != style::Overflow::kVisible;
  if (clips) {
    list.PushClip(box.content_x(), box.content_y(), box.content_width(), box.content_height());
  }

  // Block children (back to front).  Positioned children are painted by the
  // enclosing stacking context's unit pass instead.
  for (const auto& child : box.children) {
    if (!IsPositioned(*child)) {
      PaintInFlowNode(*child, list);
    }
  }

  // Floats paint above in-flow block children but below inline content
  // (CSS2.1 Appendix E), so a float's background/text is not covered by a
  // later block-level sibling.
  for (const auto& f : box.floats) {
    if (!IsPositioned(*f)) {
      PaintInFlowNode(*f, list);
    }
  }

  // Atomic inline boxes within lines.
  for (const layout::Line& line : box.lines) {
    for (const layout::InlineBox& inline_box : line.boxes) {
      if (inline_box.block_box != nullptr) {
        // An inline-block: paint its inner block layout (background, border,
        // content and children).  It carries the element's own style.  A
        // positioned one is painted by the stacking-context unit pass
        // instead (otherwise it would paint twice).
        if (!IsPositioned(*inline_box.block_box)) {
          PaintInFlowNode(*inline_box.block_box, list);
        }
      } else if (inline_box.element != nullptr &&
                 inline_box.style.visibility != style::Visibility::kHidden &&
                 (inline_box.element->tag_name() == "progress" ||
                  inline_box.element->tag_name() == "meter")) {
        // Undecorated <progress>/<meter> has no layout box of its own (it is
        // a bare replaced inline fragment like an unstyled <img>): paint the
        // gauge directly into its inline geometry.
        PaintGaugeBox(*inline_box.element,
                      inline_box.x,
                      inline_box.y,
                      inline_box.width,
                      inline_box.height,
                      list);
      } else if (inline_box.image != nullptr && !inline_box.image->empty() &&
                 inline_box.style.visibility != style::Visibility::kHidden) {
        list.DrawImage(inline_box.x,
                       inline_box.y,
                       inline_box.width,
                       inline_box.height,
                       *inline_box.image,
                       inline_box.style.object_fit);
      }
    }
  }

  // Inline element backgrounds (CSS 2.2 §8.4.1): fill behind each group of
  // consecutive runs that share a source element carrying a background colour
  // (e.g. a padded `background:#222` overlay link).  Runs whose source is the
  // block itself duplicate the block's own background, which PaintBoxSelf
  // already filled, so they are skipped.
  for (const layout::Line& line : box.lines) {
    for (std::size_t i = 0; i < line.runs.size();) {
      const layout::TextRun& first = line.runs[i];
      if (!first.visible || first.background.a == 0 || first.element == nullptr ||
          first.element == box.element) {
        ++i;
        continue;
      }
      const dom::Element* element = first.element;
      const std::uint8_t alpha = first.background.a;
      float left = first.x - first.padding_left;
      float right = first.x + first.width + first.padding_right;
      std::size_t j = i + 1;
      while (j < line.runs.size() && line.runs[j].element == element &&
             line.runs[j].background.a == alpha) {
        right = line.runs[j].x + line.runs[j].width + line.runs[j].padding_right;
        ++j;
      }
      const float top = first.y - line.baseline_offset - first.padding_top;
      const float height = line.height + first.padding_top + first.padding_bottom;
      if (right > left && height > 0.0f) {
        list.FillRect(left, top, right - left, height, first.background);
      }
      i = j;
    }
  }

  // Inline text.  Words are separate runs (that is what line breaking
  // produces), but they share one draw state, so consecutive compatible runs
  // are painted as one command: the rasterizer's per-run overhead (selector
  // lookup, UTF-8 decode, ascent) then amortizes over the whole line instead
  // of once per word.  The space between two words is not a run -- layout only
  // advances the pen -- so a gap no wider than one space is restored as a
  // space; anything wider (an atomic box, a tab, letter spacing) breaks the
  // chain and keeps the runs apart.
  for (const layout::Line& line : box.lines) {
    const layout::TextRun* pending = nullptr;
    std::string pending_text;
    float pending_end_x = 0;
    const auto flush = [&]() {
      if (pending != nullptr) {
        list.DrawText(pending->x,
                      pending->y,
                      pending_text,
                      pending->font_size,
                      pending->color,
                      pending->underline,
                      pending->font_family,
                      pending->font_weight,
                      pending->font_italic,
                      pending->line_through,
                      pending->underline_dotted);
        pending = nullptr;
        pending_text.clear();
      }
    };
    // The line's atomic boxes sorted by x: only the first one past the pen can
    // separate two runs, so each run advances this cursor instead of rescanning
    // every box (that scan was quadratic in line length).
    std::vector<float> atomic_lefts;
    atomic_lefts.reserve(line.boxes.size());
    for (const layout::InlineBox& inline_box : line.boxes) {
      atomic_lefts.push_back(inline_box.x);
    }
    std::sort(atomic_lefts.begin(), atomic_lefts.end());
    std::size_t next_atomic = 0;
    for (const layout::TextRun& run : line.runs) {
      if (!run.visible || run.text.empty()) {
        flush();
        continue;
      }
      while (next_atomic < atomic_lefts.size() && atomic_lefts[next_atomic] < run.x) {
        ++next_atomic;
      }
      const float gap = pending != nullptr ? run.x - pending_end_x : 0;
      const float space = run.font_size * 0.5f; // upper bound of one space
      // An atomic box between the pending text and this run also breaks the
      // chain: the merged text would be drawn past it.
      const bool separated = pending != nullptr && next_atomic > 0 &&
                             atomic_lefts[next_atomic - 1] >= pending_end_x &&
                             atomic_lefts[next_atomic - 1] < run.x;
      // A run with an inline background keeps its own command: its background
      // rect is painted from this run's geometry.
      const bool compatible =
          pending != nullptr && !separated && gap >= 0 && gap <= space && run.background.a == 0 &&
          run.y == pending->y && run.font_size == pending->font_size &&
          run.color.r == pending->color.r && run.color.g == pending->color.g &&
          run.color.b == pending->color.b &&           run.color.a == pending->color.a &&
          run.underline == pending->underline && run.line_through == pending->line_through &&
          run.underline_dotted == pending->underline_dotted &&
          run.font_family == pending->font_family &&
          run.font_weight == pending->font_weight && run.font_italic == pending->font_italic &&
          pending_text.size() < 4096;
      if (compatible) {
        if (gap > 0) {
          pending_text += ' ';
        }
        pending_text += run.text;
      } else {
        flush();
        pending = &run;
        pending_text = run.text;
      }
      pending_end_x = run.x + run.width;
    }
    flush();
  }

  if (clips) {
    list.PopClip();
  }
}

StackingOrder::StackingOrder(const layout::LayoutBox& root)
{
  const auto classify = [this](const layout::LayoutBox* unit) {
    const int z = unit->style.z_index.value_or(0);
    if (z < 0) {
      negative.push_back(unit);
    } else if (z > 0) {
      positive.push_back(unit);
    } else {
      zero.push_back(unit);
    }
  };

  // Walks the box tree in tree order.  A positioned box that establishes its
  // own stacking context is a unit here and its descendants are collected
  // when it paints; a z-index:auto positioned box is a unit but its own
  // positioned descendants roll UP into this context (spec behaviour).
  // In-flow context roots (opacity < 1) collect their own units.
  std::function<void(const layout::LayoutBox&)> visit = [&](const layout::LayoutBox& node) {
    const auto visit_subtree = [&](const layout::LayoutBox& child) {
      if (IsPositioned(child)) {
        classify(&child);
        if (!CreatesStackingContext(child)) {
          visit(child);
        }
      } else if (!CreatesStackingContext(child)) {
        visit(child);
      }
    };
    for (const auto& child : node.positioned_children) {
      visit_subtree(*child);
    }
    for (const auto& child : node.children) {
      visit_subtree(*child);
    }
    for (const auto& f : node.floats) {
      visit_subtree(*f);
    }
    for (const layout::Line& line : node.lines) {
      for (const layout::InlineBox& inline_box : line.boxes) {
        if (inline_box.block_box != nullptr) {
          visit_subtree(*inline_box.block_box);
        }
      }
    }
  };
  visit(root);
  const auto by_z = [](const layout::LayoutBox* a, const layout::LayoutBox* b) {
    return a->style.z_index.value_or(0) < b->style.z_index.value_or(0);
  };
  std::stable_sort(negative.begin(), negative.end(), by_z);
  std::stable_sort(positive.begin(), positive.end(), by_z);
}

// Outer box-shadows (CSS Backgrounds 3 §7.2): painted below the element's
// own background/border, last-declared first so the first shadow ends up on
// top.  The shadow follows border-radius; a fully transparent shadow is
// skipped (it is a no-op and would still cost a raster pass).
void PaintBoxShadows(const layout::LayoutBox& box, DisplayList& list)
{
  if (box.style.box_shadows.empty()) {
    return;
  }
  const float radius = box.style.border_radius.has_value()
                           ? ResolveBorderRadius(box.style.border_radius.value(), box.width)
                           : 0.0F;
  for (auto it = box.style.box_shadows.rbegin(); it != box.style.box_shadows.rend(); ++it) {
    const style::BoxShadow& shadow = *it;
    if (shadow.color.a == 0) {
      continue;
    }
    list.DrawBoxShadow(box.x,
                       box.y,
                       box.width,
                       box.height,
                       radius,
                       shadow.offset_x,
                       shadow.offset_y,
                       shadow.blur,
                       shadow.spread,
                       shadow.color);
  }
}

void Painter::PaintBoxSelf(const layout::LayoutBox& box, DisplayList& list) const
{
  PaintBoxShadows(box, list);
  if (HasNativeButtonAppearance(box)) {
    // Native button look: buttonface background + outset border as the
    // default decorations.  Author background-color/border-color
    // declarations take precedence over the native face (matching browser
    // behavior — CSS-UI-4 §7.2.3 lets a UA ignore them, but engines keep
    // author styles, e.g. `background:#2a3c54` dropdown buttons).  Border
    // widths come from layout so the content box stays consistent.
    if (box.style.background_color.has_value()) {
      FillBackground(box, box.style.background_color.value(), list);
    } else {
      FillBackground(box, kButtonFace, list);
    }
    // Author gradient layers paint over the native face; without this a
    // <button> styled with `background: linear-gradient(...)` would stay
    // buttonface grey (baidu.com's blue search button).
    PaintBackgroundGradients(box, list);
    if (box.style.border_color.has_value()) {
      list.BorderRect(box.x,
                      box.y,
                      box.width,
                      box.height,
                      box.border_top,
                      box.border_right,
                      box.border_bottom,
                      box.border_left,
                      box.style.border_color.value());
    } else if (box.border_top > 0 || box.border_right > 0 || box.border_bottom > 0 ||
               box.border_left > 0) {
      // Outset border: light top/left, dark bottom/right.
      list.BorderRect(box.x,
                      box.y,
                      box.width,
                      box.height,
                      box.border_top,
                      0,
                      0,
                      box.border_left,
                      kButtonBorderLight);
      list.BorderRect(box.x,
                      box.y,
                      box.width,
                      box.height,
                      0,
                      box.border_right,
                      box.border_bottom,
                      0,
                      kButtonBorderDark);
    }
  } else {
    // Background covers the border box.
    if (box.style.background_color.has_value()) {
      FillBackground(box, box.style.background_color.value(), list);
    }

    // CSS background-image paints over the background color (e.g. Bing's
    // wallpaper).  A missing or not-yet-decoded image is skipped.
    if (!box.background_image_url.empty() && box.background_image != nullptr &&
        !box.background_image->empty()) {
      const image::Image& bg_image = *box.background_image;
      const bool repeat_x = box.style.background_repeat_x;
      const bool repeat_y = box.style.background_repeat_y;
      if (!repeat_x && !repeat_y && box.style.background_offset_x == 0 &&
          box.style.background_offset_y == 0) {
        // no-repeat keeps the previous cover draw (a background-size: cover
        // approximation that wallpaper-style pages rely on).
        list.DrawImage(box.x, box.y, box.width, box.height, bg_image, style::ObjectFit::kCover);
      } else {
        // Tiled background (CSS Backgrounds 3 §2.4): natural-size tiles,
        // positioned by percentage and length, clipped to the border box.
        // news.cctv.com tiles 1px-wide gradient strips (repeat-x) as its
        // section backdrops; drawing one pixel with cover painted whole
        // sections a flat smeared color and buried the content.
        const float tile_w = static_cast<float>(bg_image.width);
        const float tile_h = static_cast<float>(bg_image.height);
        // A 1px axis repeated along itself is identical to one stretched
        // draw (every column/row of the source is the same); collapse it so
        // a 1px strip does not emit one command per pixel of box width.
        const bool stretch_x = repeat_x && bg_image.width == 1;
        const bool stretch_y = repeat_y && bg_image.height == 1;
        // Reduce a repeated offset modulo one tile before counting tiles.
        // Even a large negative sprite offset must not emit offscreen draws
        // or exhaust the per-axis limit before reaching the visible box.
        const auto start = [](float area, float tile, float fraction, float offset, bool repeat) {
          const float phase = (area - tile) * fraction + offset;
          if (!std::isfinite(phase))
            return 0.0F;
          if (!repeat)
            return phase;
          const float remainder = std::fmod(phase, tile);
          return remainder > 0 ? remainder - tile : remainder;
        };
        const auto count = [](float extent, float tile, float origin, bool repeat) {
          if (!repeat)
            return origin < extent && origin > -tile ? 1 : 0;
          const float n = std::ceil((extent - origin) / tile);
          return std::isfinite(n) ? static_cast<int>(std::clamp(n, 0.0F, 4096.0F)) : 0;
        };
        const float start_x = stretch_x ? 0.0F
                                        : start(box.width,
                                                tile_w,
                                                box.style.background_position_x,
                                                box.style.background_offset_x,
                                                repeat_x);
        const float start_y = stretch_y ? 0.0F
                                        : start(box.height,
                                                tile_h,
                                                box.style.background_position_y,
                                                box.style.background_offset_y,
                                                repeat_y);
        const int cols = stretch_x ? 1 : count(box.width, tile_w, start_x, repeat_x);
        const int rows = stretch_y ? 1 : count(box.height, tile_h, start_y, repeat_y);
        const float draw_w = stretch_x ? box.width : tile_w;
        const float draw_h = stretch_y ? box.height : tile_h;
        list.PushClip(box.x, box.y, box.width, box.height);
        for (int row = 0; row < rows; ++row) {
          for (int col = 0; col < cols; ++col) {
            list.DrawImage(box.x + start_x + static_cast<float>(col) * tile_w,
                           box.y + start_y + static_cast<float>(row) * tile_h,
                           draw_w,
                           draw_h,
                           bg_image,
                           style::ObjectFit::kFill);
          }
        }
        list.PopClip();
      }
    }

    // Linear-gradient background layers paint over the colour and any URL
    // image, bottom-most first (CSS Backgrounds 3 §2.1: the first declared
    // layer is painted last / on top).
    PaintBackgroundGradients(box, list);

    // Border.
    if (box.border_top > 0 || box.border_right > 0 || box.border_bottom > 0 ||
        box.border_left > 0) {
      const css::Color border_color = box.style.border_color.value_or(css::Color{0, 0, 0, 255});
      list.BorderRect(box.x,
                      box.y,
                      box.width,
                      box.height,
                      box.border_top,
                      box.border_right,
                      box.border_bottom,
                      box.border_left,
                      border_color);
    }
  }

  // Native widget innards (checkbox tick, radio dot, drop-down arrow) sit on
  // top of the chrome and under the content.
  PaintWidget(box, list);

  // A <summary> disclosure control draws its triangle in the gutter layout
  // reserved for it.
  if (box.details_summary) {
    PaintDetailsMarker(box, list);
  }

  // <progress>/<meter> gauge content: the bar fills the content box.
  if (box.element != nullptr &&
      box.style.visibility != style::Visibility::kHidden &&
      (box.element->tag_name() == "progress" || box.element->tag_name() == "meter")) {
    PaintGaugeBox(*box.element,
                  box.content_x(),
                  box.content_y(),
                  box.content_width(),
                  box.content_height(),
                  list);
  }

  // Replaced content: the decoded image drawn into the content box per
  // object-fit.
  if (box.image != nullptr && !box.image->empty()) {
    list.DrawImage(box.content_x(),
                   box.content_y(),
                   box.content_width(),
                   box.content_height(),
                   *box.image,
                   box.style.object_fit);
  }
}

} // namespace neko::paint
