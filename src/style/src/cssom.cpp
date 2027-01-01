// Serialization for script-visible CSSOM. Diagnostic ToString() formatting
// deliberately remains separate so DevTools can keep its compact hex labels.
#include "neko/style/computed_style.h"

#include <charconv>
#include <cmath>
#include <string>

namespace neko::style {
namespace {
std::string Number(float value)
{
  if (value == 0)
    return "0";
  char text[64];
  const auto result = std::to_chars(text, text + sizeof(text), value);
  return result.ec == std::errc{} ? std::string(text, result.ptr) : std::string();
}

std::string Px(float value)
{
  return Number(value) + "px";
}

std::string Linear(const CalcTerm& term)
{
  if (term.is_number)
    return Number(term.offset);
  if (term.percent == 0)
    return Px(term.offset);
  const auto percent = Number(term.percent) + "%";
  if (term.offset == 0)
    return percent;
  return "calc(" + percent + (term.offset < 0 ? " - " : " + ") + Px(std::abs(term.offset)) + ")";
}

std::string Size(const SizeSpec& size)
{
  if (size.fit_content) {
    return "fit-content";
  }
  if (size.is_extremum || size.is_clamp) {
    std::string result = size.is_clamp ? "clamp(" : size.extremum_is_max ? "max(" : "min(";
    for (std::size_t i = 0; i < size.extremum_args.size(); ++i) {
      if (i != 0)
        result += ", ";
      result += Linear(size.extremum_args[i]);
    }
    return result + ")";
  }
  if (size.is_calc)
    return Linear(size.calc);
  return Number(size.value) + (size.percent ? "%" : "px");
}

std::string Size(const std::optional<SizeSpec>& size, const char* initial = "auto")
{
  return size ? Size(*size) : initial;
}

std::string Sides(const std::string& top,
                  const std::string& right,
                  const std::string& bottom,
                  const std::string& left)
{
  if (left != right)
    return top + " " + right + " " + bottom + " " + left;
  if (top != bottom)
    return top + " " + right + " " + bottom;
  return top == right ? top : top + " " + right;
}

// CSS Color 4 §16.1.1. Prefer an exact hundredth that round-trips, otherwise
// use the closest thousandth. Integer arithmetic avoids half-step errors.
std::string Color(css::Color color)
{
  const auto rgb =
      std::to_string(color.r) + ", " + std::to_string(color.g) + ", " + std::to_string(color.b);
  if (color.a == 255)
    return "rgb(" + rgb + ")";
  const int percent = (color.a * 100 + 127) / 255;
  const int thousandths =
      (percent * 255 + 50) / 100 == color.a ? percent * 10 : (color.a * 1000 + 127) / 255;
  return "rgba(" + rgb + ", " + Number(static_cast<float>(thousandths) / 1000.0F) + ")";
}

std::string Alignment(AlignItems value)
{
  switch (value) {
  case AlignItems::kStretch:
    return "stretch";
  case AlignItems::kFlexStart:
    return "flex-start";
  case AlignItems::kFlexEnd:
    return "flex-end";
  case AlignItems::kCenter:
    return "center";
  case AlignItems::kBaseline:
    return "baseline";
  }
  return {};
}

std::string Justification(JustifyContent value)
{
  switch (value) {
  case JustifyContent::kFlexStart:
    return "flex-start";
  case JustifyContent::kFlexEnd:
    return "flex-end";
  case JustifyContent::kCenter:
    return "center";
  case JustifyContent::kSpaceAround:
    return "space-around";
  case JustifyContent::kSpaceBetween:
    return "space-between";
  case JustifyContent::kSpaceEvenly:
    return "space-evenly";
  }
  return {};
}
} // namespace

std::map<std::string, std::string> SerializeForCssom(const ComputedStyle& s)
{
  auto out = s.custom_properties.values();
  out["display"] = ToString(s.display);
  out["position"] = ToString(s.position);
  out["float"] = s.floating == Float::kLeft    ? "left"
                 : s.floating == Float::kRight ? "right"
                                               : "none";
  out["width"] = Size(s.width);
  out["height"] = Size(s.height);
  out["min-width"] = Size(s.min_width);
  out["max-width"] = Size(s.max_width, "none");
  out["min-height"] = Size(s.min_height);
  out["max-height"] = Size(s.max_height, "none");
  out["box-sizing"] = s.box_sizing == BoxSizing::kBorderBox ? "border-box" : "content-box";
  out["margin-top"] = s.margin_top_auto ? "auto" : Size(s.margin_top);
  out["margin-right"] = s.margin_right_auto ? "auto" : Size(s.margin_right);
  out["margin-bottom"] = s.margin_bottom_auto ? "auto" : Size(s.margin_bottom);
  out["margin-left"] = s.margin_left_auto ? "auto" : Size(s.margin_left);
  out["margin"] = Sides(
      out.at("margin-top"), out.at("margin-right"), out.at("margin-bottom"), out.at("margin-left"));
  out["padding-top"] = Size(s.padding_top);
  out["padding-right"] = Size(s.padding_right);
  out["padding-bottom"] = Size(s.padding_bottom);
  out["padding-left"] = Size(s.padding_left);
  out["padding"] = Sides(out.at("padding-top"),
                         out.at("padding-right"),
                         out.at("padding-bottom"),
                         out.at("padding-left"));
  out["border-top-width"] = Size(s.border_top);
  out["border-right-width"] = Size(s.border_right);
  out["border-bottom-width"] = Size(s.border_bottom);
  out["border-left-width"] = Size(s.border_left);
  out["border-width"] = Sides(out.at("border-top-width"),
                              out.at("border-right-width"),
                              out.at("border-bottom-width"),
                              out.at("border-left-width"));
  out["border-radius"] = Size(s.border_radius, "0px");
  out["border-style"] = s.border_style == BorderStyle::kSolid    ? "solid"
                        : s.border_style == BorderStyle::kDashed ? "dashed"
                        : s.border_style == BorderStyle::kDotted ? "dotted"
                                                                 : "none";
  out["top"] = s.top_auto ? "auto" : Size(s.top);
  out["right"] = s.right_auto ? "auto" : Size(s.right);
  out["bottom"] = s.bottom_auto ? "auto" : Size(s.bottom);
  out["left"] = s.left_auto ? "auto" : Size(s.left);
  out["inset"] = Sides(out.at("top"), out.at("right"), out.at("bottom"), out.at("left"));
  out["z-index"] = s.z_index ? std::to_string(*s.z_index) : "auto";
  out["font-size"] = Px(s.font_size);
  out["font-family"] = s.font_family;
  out["font-style"] = s.font_italic ? "italic" : "normal";
  out["font-weight"] = std::to_string(s.font_weight);
  out["line-height"] = Px(s.line_height);
  out["text-align"] = ToString(s.text_align);
  {
    std::string decoration;
    if (s.text_decoration_underline) {
      decoration = "underline";
    }
    if (s.text_decoration_line_through) {
      if (!decoration.empty()) {
        decoration += " ";
      }
      decoration += "line-through";
    }
    if (!decoration.empty() && s.text_decoration_style == TextDecorationStyle::kDotted) {
      decoration += " dotted";
    }
    out["text-decoration"] = decoration.empty() ? "none" : decoration;
  }
  out["color"] = Color(s.color.value_or(css::Color{}));
  out["border-color"] = s.border_color ? Color(*s.border_color) : out.at("color");
  out["background-color"] = Color(s.background_color.value_or(css::Color{0, 0, 0, 0}));
  out["opacity"] = Number(s.opacity);
  out["zoom"] = Number(s.zoom);
  out["pointer-events"] = s.pointer_events == PointerEvents::kNone ? "none" : "auto";
  out["visibility"] = s.visibility == Visibility::kHidden ? "hidden" : "visible";
  out["overflow"] = s.overflow == Overflow::kHidden   ? "hidden"
                    : s.overflow == Overflow::kAuto   ? "auto"
                    : s.overflow == Overflow::kScroll ? "scroll"
                                                      : "visible";
  out["white-space"] = s.white_space == WhiteSpace::kNowrap    ? "nowrap"
                       : s.white_space == WhiteSpace::kPre     ? "pre"
                       : s.white_space == WhiteSpace::kPreWrap ? "pre-wrap"
                       : s.white_space == WhiteSpace::kPreLine ? "pre-line"
                                                               : "normal";
  out["flex-direction"] = ToString(s.flex_direction);
  out["flex-wrap"] = s.flex_wrap == FlexWrap::kWrap          ? "wrap"
                     : s.flex_wrap == FlexWrap::kWrapReverse ? "wrap-reverse"
                                                             : "nowrap";
  out["flex-grow"] = Number(s.flex_grow);
  out["flex-shrink"] = Number(s.flex_shrink);
  out["flex-basis"] = Size(s.flex_basis);
  out["order"] = std::to_string(s.order);
  out["justify-content"] = Justification(s.justify_content);
  out["align-items"] = Alignment(s.align_items);
  out["align-self"] = s.align_self ? Alignment(*s.align_self) : "auto";
  out["row-gap"] = Px(s.row_gap);
  out["column-gap"] = Px(s.column_gap);
  out["gap"] = s.row_gap == s.column_gap ? Px(s.row_gap) : Px(s.row_gap) + " " + Px(s.column_gap);
  return out;
}
} // namespace neko::style
