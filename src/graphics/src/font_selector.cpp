#include "neko/graphics/font_selector.h"

#include "neko/base/string_util.h"
#include "neko/graphics/font_face.h"
#include "neko/graphics/font_library.h"
#include "neko/graphics/system_fonts.h"
#include "neko/graphics/utf8.h"

#include <algorithm>
#include <cctype>
#include <ft2build.h>
#include <locale>
#include <string>
#include <string_view>
#include <vector>
#include FT_FREETYPE_H

#include "internal.h"

namespace neko::graphics {
namespace {

// Lowercased |language| with '_' normalized to '-'.
std::string NormalizeLanguage(std::string_view language)
{
  std::string tag;
  tag.reserve(language.size());
  for (const char c : language) {
    tag.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c == '_' ? '-' : c))));
  }
  return tag;
}

// The regional face a CJK collection should use for |language|, as the
// family-name suffix Noto/Source Han use ("SC", "TC", "HK", "JP", "KR").
// Empty when the language says nothing about the CJK script.
std::string DesiredCjkFaceSuffix(std::string_view language)
{
  const std::string tag = NormalizeLanguage(language);
  const std::size_t dash = tag.find('-');
  const std::string primary = tag.substr(0, dash);
  if (primary == "zh") {
    if (tag.find("-tw") != std::string::npos || tag.find("-mo") != std::string::npos) {
      return "TC";
    }
    if (tag.find("-hk") != std::string::npos) {
      return "HK";
    }
    return "SC"; // zh-CN / zh-SG / zh-MY / bare zh
  }
  if (primary == "ja") {
    return "JP";
  }
  if (primary == "ko") {
    return "KR";
  }
  return {};
}

std::string Trim(std::string_view s)
{
  std::size_t begin = 0;
  std::size_t end = s.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(s[begin])) != 0) {
    ++begin;
  }
  while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1])) != 0) {
    --end;
  }
  return std::string(s.substr(begin, end - begin));
}

// Strips surrounding quotes from a CSS family name ("Noto Sans" or 'Noto').
std::string Unquote(std::string_view s)
{
  if (s.size() >= 2 &&
      ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
    return std::string(s.substr(1, s.size() - 2));
  }
  return std::string(s);
}

} // namespace

FontSelector::FontSelector(const FontLibrary& library,
                           std::string_view family,
                           int weight,
                           bool italic,
                           const std::vector<const FontFace*>& preseed_faces,
                           std::string_view language)
    : library_(library), weight_(weight), italic_(italic)
{
  // The document language decides which regional face of a CJK collection is
  // used; the user's locale stands in when the document declares none.
  language_ = language.empty() ? UserLanguage() : std::string(language);
  const std::string family_lower = base::ToLower(std::string(family));
  monospace_requested_ = family_lower.find("monospace") != std::string::npos ||
                         family_lower.find("mono") != std::string::npos;
  // Web fonts (@font-face) take priority over system resolution.
  for (const FontFace* face : preseed_faces) {
    if (face != nullptr && face->valid()) {
      faces_.push_back(face);
    }
  }

  // Split the CSS family list on commas.
  std::size_t start = 0;
  while (start <= family.size()) {
    const std::size_t comma = family.find(',', start);
    const std::string_view part = family.substr(
        start, comma == std::string_view::npos ? family.size() - start : comma - start);
    AddFamily(library_, Trim(part));
    if (comma == std::string_view::npos) {
      break;
    }
    start = comma + 1;
  }

  // Chinese fallback: append the platform CJK face(s) if not already present,
  // so Han characters always find a glyph.
  const std::vector<std::string> cjk_paths = FindSystemFonts(GenericFamily::kCjkSans);
  for (const std::string& path : cjk_paths) {
    const FontFace* face =
        library_.LoadFace(path, SelectFaceIndexForLanguage(path, language_, monospace_requested_));
    AppendFaceIfNew(face);
  }

  // Every other non-Latin script falls back to the platform's script faces
  // (Arabic, Hebrew, Thai, Indic, ...).  Without them any text outside Han/Kana/
  // Hangul rendered as tofu even though the system had a font for it
  // (example.com serves an Arabic paragraph: every glyph was a box).
  for (const std::string& path : FindScriptFallbackFonts()) {
    AppendFaceIfNew(library_.LoadFace(path));
  }
}

void FontSelector::AppendFaceIfNew(const FontFace* face)
{
  if (face == nullptr) {
    return;
  }
  const bool already =
      std::any_of(faces_.begin(), faces_.end(), [&](const FontFace* f) { return f == face; });
  if (!already) {
    faces_.push_back(face);
  }
}

int SelectFaceIndexForLanguage(const std::string& path,
                               std::string_view language,
                               bool prefer_monospace)
{
  FT_Library library = SharedFreeTypeLibrary();
  if (library == nullptr) {
    return 0;
  }
  FT_Face probe = nullptr;
  if (FT_New_Face(library, path.c_str(), 0, &probe) != 0) {
    return 0;
  }
  const long num_faces = probe->num_faces;
  FT_Done_Face(probe);
  if (num_faces <= 1) {
    return 0;
  }
  const std::string suffix = DesiredCjkFaceSuffix(language);
  int best_index = 0;
  int best_score = 0;
  for (long index = 0; index < num_faces; ++index) {
    if (FT_New_Face(library, path.c_str(), index, &probe) != 0) {
      continue;
    }
    int score = 0;
    if (probe->family_name != nullptr) {
      const std::string name = base::ToLower(probe->family_name);
      if (!suffix.empty()) {
        const std::string needle = " " + base::ToLower(suffix);
        if (name.size() >= needle.size() &&
            name.compare(name.size() - needle.size(), needle.size(), needle) == 0) {
          score += 4;
        }
      }
      const bool mono = name.find("mono") != std::string::npos;
      if (mono == prefer_monospace) {
        score += 2;
      }
    }
    FT_Done_Face(probe);
    if (score > best_score) {
      best_score = score;
      best_index = static_cast<int>(index);
    }
  }
  return best_index;
}

std::string UserLanguage()
{
  try {
    const std::string name = std::locale("").name(); // e.g. "zh_CN.UTF-8"
    const std::size_t dot = name.find('.');
    std::string tag = name.substr(0, dot);
    for (char& c : tag) {
      if (c == '_') {
        c = '-';
      }
    }
    return tag;
  } catch (const std::exception&) {
    return {};
  }
}

void FontSelector::AddFamily(const FontLibrary& library, std::string_view family_name)
{
  if (family_name.empty()) {
    return;
  }
  const std::string key = base::ToLower(Unquote(family_name));
  GenericFamily generic = GenericFamily::kSansSerif;
  bool is_generic = true;
  if (key == "sans-serif" || key == "cursive" || key == "fantasy") {
    generic = GenericFamily::kSansSerif;
  } else if (key == "serif") {
    generic = GenericFamily::kSerif;
  } else if (key == "monospace") {
    generic = GenericFamily::kMonospace;
  } else {
    is_generic = false;
  }

  std::vector<std::string> paths;
  if (is_generic) {
    paths = FindSystemFonts(generic);
  } else {
    const std::string resolved = ResolveFamilyName(Unquote(family_name));
    if (!resolved.empty()) {
      paths.push_back(resolved);
    }
  }
  for (const std::string& path : paths) {
    // Pick the bold/italic variant when requested and available.
    const std::string selected =
        (weight_ >= 600 || italic_) ? FindFontVariant(path, weight_, italic_) : path;
    if (const FontFace* face = library.LoadFace(selected)) {
      faces_.push_back(face);
    }
  }
}

const FontFace* FontSelector::FaceForCodePoint(uint32_t code_point) const
{
  for (const FontFace* face : faces_) {
    if (face->HasGlyph(code_point)) {
      return face;
    }
  }
  return faces_.empty() ? nullptr : faces_[0]; // last resort: .notdef
}

float FontSelector::TextWidth(std::string_view text, float px_size) const
{
  // Memoize per (text, size): layout measures the same strings repeatedly.
  // The key is a single string (text + size) so one allocation covers both.
  std::string key;
  key.reserve(text.size() + 8);
  key.append(text);
  key.push_back('\x1f');
  key.append(std::to_string(px_size));

  {
    std::lock_guard<std::mutex> lock(width_mutex_);
    const auto it = width_cache_.find(key);
    if (it != width_cache_.end()) {
      return it->second;
    }
  }

  std::vector<uint32_t> code_points;
  DecodeUtf8(text, code_points);
  float width = 0;
  for (const uint32_t code_point : code_points) {
    width += Advance(code_point, px_size);
  }

  std::lock_guard<std::mutex> lock(width_mutex_);
  if (width_cache_.size() >= kWidthCacheCap) {
    width_cache_.clear();
  }
  width_cache_.emplace(std::move(key), width);
  return width;
}

float FontSelector::Advance(uint32_t code_point, float px_size) const
{
  const FontFace* face = FaceForCodePoint(code_point);
  return face != nullptr ? face->Advance(code_point, px_size) : 0.0f;
}

std::optional<RasterizedGlyph> FontSelector::RenderGlyph(uint32_t code_point, float px_size) const
{
  const FontFace* face = FaceForCodePoint(code_point);
  return face != nullptr ? face->RenderGlyph(code_point, px_size) : std::nullopt;
}

float FontSelector::Ascent(float px_size) const
{
  const FontFace* face = PrimaryFace();
  return face != nullptr ? face->Ascent(px_size) : 0.0f;
}

float FontSelector::Descent(float px_size) const
{
  const FontFace* face = PrimaryFace();
  return face != nullptr ? face->Descent(px_size) : 0.0f;
}

} // namespace neko::graphics
