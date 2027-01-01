#pragma once

#include "neko/css/color.h"
#include "neko/style/computed_style.h"

#include <string>
#include <vector>

namespace neko::image {
struct Image;
}

namespace neko::paint {

// Retained drawing commands.  Coordinates are in the page's coordinate space
// (top-left origin, y down), matching layout output.
enum class CommandType
{
  kFillRect,
  kFillRoundRect,
  // Linear-gradient fill (CSS Images 3 §3.1.1): |x|/|y|/|width|/|height| is
  // the fill box (the background-clip box), |radius| rounds it, and the
  // gradient line is computed over that same box.  Stops are interpolated in
  // premultiplied sRGB by the rasterizer.
  kFillLinearGradient,
  kBorderRect,
  kDrawBoxShadow,
  kDrawText,
  kDrawImage,
  kPushClip, // clip subsequent commands to the rect until kPopClip
  kPopClip,
  // Group opacity (CSS Color 4 §3.2): every command between kPushGroup and
  // the matching kPopGroup is rasterized into an offscreen buffer and
  // composited as ONE unit with |alpha|, so overlapping subtree content does
  // not double-blend (per-command alpha would).  Groups nest.
  kPushGroup,
  kPopGroup,
  // position: fixed subtree: commands between kPushFixed and the matching
  // kPopFixed are viewport-pinned — the rasterizer applies no scroll shift
  // to them (they are laid out at their scroll-0 document position).
  kPushFixed,
  kPopFixed
};

struct DrawCommand
{
  CommandType type = CommandType::kFillRect;

  // Rectangle (border box for kFillRect / kFillRoundRect / kBorderRect).
  float x = 0;
  float y = 0;
  float width = 0;
  float height = 0;
  css::Color color{0, 0, 0, 255};

  // Corner radius (px) for kFillRoundRect / kFillLinearGradient.
  float radius = 0;

  // Linear gradient for kFillLinearGradient.  Angle convention matches
  // style::LinearGradient (0deg = up, 90deg = right, 180deg = down).
  float gradient_angle_deg = 180.0F;
  std::vector<style::LinearGradientStop> gradient_stops;

  // Group alpha in [0, 1] for kPushGroup.
  float alpha = 1.0f;

  // Border widths (top, right, bottom, left) for kBorderRect.
  float border_top = 0;
  float border_right = 0;
  float border_bottom = 0;
  float border_left = 0;

  // Text for kDrawText.
  std::string text;
  std::string font_family = "sans-serif"; // CSS font-family for glyph selection
  int font_weight = 400;
  bool font_italic = false;
  float font_size = 16;
  css::Color text_color{0, 0, 0, 255};
  bool underline = false;
  // text-decoration-line: line-through and text-decoration-style: dotted
  // (CSS Text Decoration 3): the rasterizer draws the extra deco line(s).
  bool line_through = false;
  bool underline_dotted = false;

  // Image for kDrawImage: drawn into (x, y, width, height) per |object_fit|.
  const image::Image* image = nullptr;
  style::ObjectFit object_fit = style::ObjectFit::kFill;

  // kDrawBoxShadow: x/y/width/height/radius are the element's border box;
  // the shadow shape is that box shifted by (shadow_offset_x,
  // shadow_offset_y), inflated by |shadow_spread| and blurred by
  // |shadow_blur| (Gaussian sigma = blur / 2, approximated by box blurs).
  float shadow_offset_x = 0;
  float shadow_offset_y = 0;
  float shadow_blur = 0;
  float shadow_spread = 0;
};

// A sequence of retained paint commands, built from the layout tree.
class DisplayList
{
public:
  void FillRect(float x, float y, float width, float height, css::Color color);
  void FillRoundRect(float x, float y, float width, float height, float radius, css::Color color);
  void FillLinearGradient(float x,
                          float y,
                          float width,
                          float height,
                          float radius,
                          float angle_deg,
                          std::vector<style::LinearGradientStop> stops);
  void BorderRect(float x,
                  float y,
                  float width,
                  float height,
                  float top,
                  float right,
                  float bottom,
                  float left,
                  css::Color color);
  // Outer box-shadow (CSS Backgrounds 3 §7.2): a rounded rect the size of the
  // border box (x, y, width, height, radius), shifted by (offset_x, offset_y),
  // inflated by |spread| and blurred by |blur|.  Painted below the element's
  // background.
  void DrawBoxShadow(float x,
                     float y,
                     float width,
                     float height,
                     float radius,
                     float offset_x,
                     float offset_y,
                     float blur,
                     float spread,
                     css::Color color);
  void DrawText(float x,
                float y,
                std::string text,
                float font_size,
                css::Color color,
                bool underline = false,
                std::string font_family = "sans-serif",
                int font_weight = 400,
                bool font_italic = false,
                bool line_through = false,
                bool underline_dotted = false);
  void DrawImage(float x,
                 float y,
                 float width,
                 float height,
                 const image::Image& image,
                 style::ObjectFit object_fit);
  // Pushes a clip rectangle (padding box) that restricts every following
  // command until the matching PopClip.  Clips nest; each is intersected
  // with the enclosing clip.
  void PushClip(float x, float y, float width, float height);
  void PopClip();
  // Group opacity: commands between PushGroup and the matching PopGroup are
  // composited as one unit with |alpha| in [0, 1].  Groups nest; an inner
  // group's output is itself part of its outer group's content.
  void PushGroup(float alpha);
  void PopGroup();
  // position: fixed subtree: commands between PushFixed and the matching
  // PopFixed are viewport-pinned (drawn where they are laid out regardless
  // of the rasterizer's scroll offset).
  void PushFixed();
  void PopFixed();
  // A frame with viewport-pinned pixels cannot be scrolled as a single image.
  [[nodiscard]] bool has_fixed_content() const
  {
    return has_fixed_content_;
  }
  // Applies a uniform page scale to all geometric commands. Used for legacy
  // CSS zoom after layout has run in unscaled CSS pixels.
  void Scale(float factor);

  const std::vector<DrawCommand>& commands() const
  {
    return commands_;
  }
  std::size_t size() const
  {
    return commands_.size();
  }

private:
  std::vector<DrawCommand> commands_;
  bool has_fixed_content_ = false;
};

} // namespace neko::paint
