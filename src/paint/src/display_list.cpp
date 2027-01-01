#include "neko/paint/display_list.h"

#include "neko/image/image.h"

#include <string>
#include <utility>

namespace neko::paint {

void DisplayList::FillRect(float x, float y, float width, float height, css::Color color)
{
  DrawCommand command;
  command.type = CommandType::kFillRect;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.color = color;
  commands_.push_back(std::move(command));
}

void DisplayList::FillRoundRect(
    float x, float y, float width, float height, float radius, css::Color color)
{
  DrawCommand command;
  command.type = CommandType::kFillRoundRect;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.radius = radius;
  command.color = color;
  commands_.push_back(std::move(command));
}

void DisplayList::FillLinearGradient(float x,
                                     float y,
                                     float width,
                                     float height,
                                     float radius,
                                     float angle_deg,
                                     std::vector<style::LinearGradientStop> stops)
{
  if (stops.empty()) {
    return;
  }
  DrawCommand command;
  command.type = CommandType::kFillLinearGradient;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.radius = radius;
  command.gradient_angle_deg = angle_deg;
  command.gradient_stops = std::move(stops);
  commands_.push_back(std::move(command));
}

void DisplayList::BorderRect(float x,
                             float y,
                             float width,
                             float height,
                             float top,
                             float right,
                             float bottom,
                             float left,
                             css::Color color)
{
  DrawCommand command;
  command.type = CommandType::kBorderRect;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.border_top = top;
  command.border_right = right;
  command.border_bottom = bottom;
  command.border_left = left;
  command.color = color;
  commands_.push_back(std::move(command));
}

void DisplayList::DrawBoxShadow(float x,
                                float y,
                                float width,
                                float height,
                                float radius,
                                float offset_x,
                                float offset_y,
                                float blur,
                                float spread,
                                css::Color color)
{
  DrawCommand command;
  command.type = CommandType::kDrawBoxShadow;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.radius = radius;
  command.shadow_offset_x = offset_x;
  command.shadow_offset_y = offset_y;
  command.shadow_blur = blur;
  command.shadow_spread = spread;
  command.color = color;
  commands_.push_back(std::move(command));
}

void DisplayList::DrawText(float x,
                           float y,
                           std::string text,
                           float font_size,
                           css::Color color,
                           bool underline,
                           std::string font_family,
                           int font_weight,
                           bool font_italic,
                           bool line_through,
                           bool underline_dotted)
{
  DrawCommand command;
  command.type = CommandType::kDrawText;
  command.x = x;
  command.y = y;
  command.text = std::move(text);
  command.font_family = std::move(font_family);
  command.font_weight = font_weight;
  command.font_italic = font_italic;
  command.font_size = font_size;
  command.text_color = color;
  command.underline = underline;
  command.line_through = line_through;
  command.underline_dotted = underline_dotted;
  commands_.push_back(std::move(command));
}

void DisplayList::DrawImage(float x,
                            float y,
                            float width,
                            float height,
                            const image::Image& image,
                            style::ObjectFit object_fit)
{
  DrawCommand command;
  command.type = CommandType::kDrawImage;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.image = &image;
  command.object_fit = object_fit;
  commands_.push_back(std::move(command));
}

void DisplayList::PushClip(float x, float y, float width, float height)
{
  DrawCommand command;
  command.type = CommandType::kPushClip;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  commands_.push_back(std::move(command));
}

void DisplayList::PopClip()
{
  DrawCommand command;
  command.type = CommandType::kPopClip;
  commands_.push_back(std::move(command));
}

void DisplayList::PushGroup(float alpha)
{
  DrawCommand command;
  command.type = CommandType::kPushGroup;
  command.alpha = alpha;
  commands_.push_back(std::move(command));
}

void DisplayList::PopGroup()
{
  DrawCommand command;
  command.type = CommandType::kPopGroup;
  commands_.push_back(std::move(command));
}

void DisplayList::PushFixed()
{
  DrawCommand command;
  command.type = CommandType::kPushFixed;
  commands_.push_back(std::move(command));
  has_fixed_content_ = true;
}

void DisplayList::PopFixed()
{
  DrawCommand command;
  command.type = CommandType::kPopFixed;
  commands_.push_back(std::move(command));
}

void DisplayList::Scale(float factor)
{
  if (factor == 1.0f) {
    return;
  }
  for (DrawCommand& command : commands_) {
    command.x *= factor;
    command.y *= factor;
    command.width *= factor;
    command.height *= factor;
    command.radius *= factor;
    command.border_top *= factor;
    command.border_right *= factor;
    command.border_bottom *= factor;
    command.border_left *= factor;
    command.font_size *= factor;
    command.shadow_offset_x *= factor;
    command.shadow_offset_y *= factor;
    command.shadow_blur *= factor;
    command.shadow_spread *= factor;
  }
}

} // namespace neko::paint
