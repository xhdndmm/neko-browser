#include "neko/graphics/system_fonts.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace neko::graphics {
namespace {

bool FileExists(const std::string& path)
{
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return false;
  }
  std::fclose(file);
  return true;
}

// Candidate full paths per generic family, tried in order.  Covers the common
// Linux distro layouts plus Windows/macOS defaults; intentionally small (no
// fontconfig).
std::vector<std::string> Candidates(GenericFamily family)
{
#if defined(_WIN32)
  const std::string dir = "C:/Windows/Fonts/";
  switch (family) {
  case GenericFamily::kSansSerif:
    return {dir + "segoeui.ttf", dir + "arial.ttf"};
  case GenericFamily::kSerif:
    return {dir + "times.ttf", dir + "georgia.ttf"};
  case GenericFamily::kMonospace:
    return {dir + "consola.ttf", dir + "cour.ttf"};
  case GenericFamily::kCjkSans:
    return {dir + "msyh.ttc", dir + "simhei.ttf", dir + "simsun.ttc"};
  }
#elif defined(__APPLE__)
  const std::string sys = "/System/Library/Fonts/";
  const std::string sup = "/System/Library/Fonts/Supplemental/";
  switch (family) {
  case GenericFamily::kSansSerif:
    return {sys + "Helvetica.ttc", sup + "Arial.ttf"};
  case GenericFamily::kSerif:
    return {sys + "Times.ttc", sup + "Times New Roman.ttf"};
  case GenericFamily::kMonospace:
    return {sys + "Menlo.ttc", sup + "Courier New.ttf"};
  case GenericFamily::kCjkSans:
    return {sys + "PingFang.ttc", sup + "Songti.ttc"};
  }
#else
  switch (family) {
  case GenericFamily::kSansSerif:
    return {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf",
            "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
            "/usr/share/fonts/dejavu/DejaVuSans.ttf"};
  case GenericFamily::kSerif:
    return {"/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf",
            "/usr/share/fonts/liberation/LiberationSerif-Regular.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf"};
  case GenericFamily::kMonospace:
    return {"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
            "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf"};
  case GenericFamily::kCjkSans:
    return {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttf",
            "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
            "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"};
  }
#endif
  return {};
}

// Lowercased alphanumeric-only form of |s|, for forgiving filename matching.
std::string Fold(std::string_view s)
{
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
  }
  return out;
}

// True when the folded filename contains the folded needle.
bool NameMatches(std::string_view filename, std::string_view needle)
{
  const std::string f = Fold(filename);
  const std::string n = Fold(needle);
  return f.find(n) != std::string::npos;
}

#if !defined(_WIN32) && !defined(__APPLE__)
// Per-user font directories.  Fonts installed for one user (the common way to
// add CJK support without root) live here, not under /usr/share/fonts, so the
// system list alone misses them.  Mirrors fontconfig's user directories.
std::vector<std::string> UserFontDirs()
{
  std::vector<std::string> dirs;
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && xdg[0] != '\0') {
    dirs.emplace_back(std::string(xdg) + "/fonts/");
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    dirs.emplace_back(std::string(home) + "/.local/share/fonts/");
    dirs.emplace_back(std::string(home) + "/.fonts/");
  }
  return dirs;
}

// File names probed inside each user font directory, per generic family.
std::vector<std::string> UserFontFileNames(GenericFamily family)
{
  switch (family) {
  case GenericFamily::kSansSerif:
    return {"DejaVuSans.ttf", "LiberationSans-Regular.ttf", "NotoSans-Regular.ttf"};
  case GenericFamily::kSerif:
    return {"DejaVuSerif.ttf", "LiberationSerif-Regular.ttf", "NotoSerif-Regular.ttf"};
  case GenericFamily::kMonospace:
    return {"DejaVuSansMono.ttf", "LiberationMono-Regular.ttf", "NotoSansMono-Regular.ttf"};
  case GenericFamily::kCjkSans:
    return {"NotoSansCJK-Regular.ttc",
            "NotoSansCJK-Regular.ttf",
            "NotoSansSC-Regular.otf",
            "wqy-microhei.ttc",
            "DroidSansFallbackFull.ttf"};
  }
  return {};
}
#endif

} // namespace

std::vector<std::string> FindSystemFonts(GenericFamily family)
{
  std::vector<std::string> found;
  for (const std::string& path : Candidates(family)) {
    if (FileExists(path)) {
      found.push_back(path);
    }
  }
#if !defined(_WIN32) && !defined(__APPLE__)
  // User-installed fonts are a first-class source on Linux: a per-user CJK
  // font must be usable even though it is not under /usr/share/fonts.
  for (const std::string& dir : UserFontDirs()) {
    for (const std::string& name : UserFontFileNames(family)) {
      const std::string path = dir + name;
      if (FileExists(path)) {
        found.push_back(path);
      }
    }
  }
#endif
  return found;
}

std::vector<std::string> FindScriptFallbackFonts()
{
#if defined(_WIN32)
  static const char* const kCandidates[] = {
      "C:/Windows/Fonts/tahoma.ttf",  // Arabic, Hebrew, Thai
      "C:/Windows/Fonts/micross.ttf", // Microsoft Sans Serif (many scripts)
      "C:/Windows/Fonts/seguisym.ttf",
      "C:/Windows/Fonts/ebrima.ttf",   // NKo, Ethiopic, Tifinagh
      "C:/Windows/Fonts/mangal.ttf",   // Devanagari
      "C:/Windows/Fonts/ntailu.ttf",   // Thai
      "C:/Windows/Fonts/leelawui.ttf", // Indic
  };
#elif defined(__APPLE__)
  static const char* const kCandidates[] = {
      "/System/Library/Fonts/GeezaPro.ttf", // Arabic
      "/System/Library/Fonts/Supplemental/Arial Hebrew.ttf",
      "/System/Library/Fonts/Thonburi.ttf", // Thai
      "/System/Library/Fonts/Supplemental/Kohinoor Devanagari.ttc",
      "/System/Library/Fonts/Supplemental/Tamil Sangam MN.ttc",
      "/System/Library/Fonts/Supplemental/Kefa.ttf",
      "/System/Library/Fonts/Supplemental/NotoSansGurmukhi.ttf",
  };
#else
  // Debian/Ubuntu/Arch/Fedora install the Noto script families under one of
  // these directories.
  static const char* const kDirectories[] = {
      "/usr/share/fonts/noto/",
      "/usr/share/fonts/truetype/noto/",
      "/usr/share/fonts/google-noto/",
      "/usr/share/fonts/TTF/",
  };
  static const char* const kFiles[] = {
      "NotoSansArabic-Regular.ttf",
      "NotoSansHebrew-Regular.ttf",
      "NotoSansThai-Regular.ttf",
      "NotoSansDevanagari-Regular.ttf",
      "NotoSansBengali-Regular.ttf",
      "NotoSansTamil-Regular.ttf",
      "NotoSansTelugu-Regular.ttf",
      "NotoSansKannada-Regular.ttf",
      "NotoSansMalayalam-Regular.ttf",
      "NotoSansGujarati-Regular.ttf",
      "NotoSansGurmukhi-Regular.ttf",
      "NotoSansSinhala-Regular.ttf",
      "NotoSansMyanmar-Regular.ttf",
      "NotoSansKhmer-Regular.ttf",
      "NotoSansGeorgian-Regular.ttf",
      "NotoSansArmenian-Regular.ttf",
      "NotoSansEthiopic-Regular.ttf",
  };
#endif
  std::vector<std::string> found;
#if !defined(_WIN32) && !defined(__APPLE__)
  for (const char* dir : kDirectories) {
    for (const char* file : kFiles) {
      const std::string path = std::string(dir) + file;
      if (FileExists(path)) {
        found.push_back(path);
      }
    }
  }
  // User-installed script fonts, same directories as the family fallbacks.
  for (const std::string& dir : UserFontDirs()) {
    for (const char* file : kFiles) {
      const std::string path = dir + file;
      if (FileExists(path)) {
        found.push_back(path);
      }
    }
  }
#else
  for (const char* file : kCandidates) {
    if (FileExists(file)) {
      found.push_back(file);
    }
  }
#endif
  return found;
}

std::string ResolveFamilyName(std::string_view name)
{
  if (NameMatches(name, "noto sans cjk") || NameMatches(name, "source han sans") ||
      NameMatches(name, "wqy") || NameMatches(name, "wenquanyi")) {
    for (const std::string& path : FindSystemFonts(GenericFamily::kCjkSans)) {
      if (NameMatches(path, "notosanscjk") || NameMatches(path, "sourcehan") ||
          NameMatches(path, "wqy")) {
        return path;
      }
    }
    const std::vector<std::string> fonts = FindSystemFonts(GenericFamily::kCjkSans);
    if (!fonts.empty()) {
      return fonts[0];
    }
  }
  if (NameMatches(name, "microsoft yahei") || name == "微软雅黑") {
#if defined(_WIN32)
    return "C:/Windows/Fonts/msyh.ttc";
#endif
  }
  if (NameMatches(name, "pingfang")) {
#if defined(__APPLE__)
    return "/System/Library/Fonts/PingFang.ttc";
#endif
  }
  // Generic Latin families by filename match against the platform candidates.
  for (const GenericFamily family :
       {GenericFamily::kSansSerif, GenericFamily::kSerif, GenericFamily::kMonospace}) {
    for (const std::string& path : FindSystemFonts(family)) {
      if (NameMatches(path, name)) {
        return path;
      }
    }
  }
  return {};
}

std::string FindFontVariant(const std::string& base_path, int weight, bool italic)
{
  if (weight < 600 && !italic) {
    return base_path; // regular requested
  }
  const std::size_t slash = base_path.find_last_of("/\\");
  const std::size_t dot = base_path.find_last_of('.');
  if (slash == std::string::npos || dot == std::string::npos || dot <= slash + 1) {
    return base_path;
  }
  const std::string dir = base_path.substr(0, slash + 1);
  const std::string ext = base_path.substr(dot);
  std::string name = base_path.substr(slash + 1, dot - slash - 1);

  // Drop a trailing style marker so "LiberationSans-Regular.ttf" becomes
  // "LiberationSans" and "DejaVuSans.ttf" stays as-is.  DejaVu names its
  // italic faces "Oblique".
  for (const char* marker :
       {"-BoldItalic", "-BoldOblique", "-Italic", "-Oblique", "-Bold", "-Regular", "-Medium"}) {
    const std::string m = marker;
    if (name.size() > m.size() && name.compare(name.size() - m.size(), m.size(), m) == 0) {
      name = name.substr(0, name.size() - m.size());
      break;
    }
  }

  // Preferred variants in order of specificity (both "Italic" and DejaVu's
  // "Oblique" naming are tried).
  std::vector<std::string> candidates;
  const bool bold = weight >= 600;
  if (bold && italic) {
    candidates = {
        name + "-BoldItalic", name + "BoldItalic", name + "-BoldOblique", name + "BoldOblique"};
  } else if (bold) {
    candidates = {name + "-Bold", name + "Bold"};
  } else {
    candidates = {name + "-Italic", name + "Italic", name + "-Oblique", name + "Oblique"};
  }
  for (const std::string& candidate : candidates) {
    const std::string path = dir + candidate + ext;
    if (FileExists(path)) {
      return path;
    }
  }
  return base_path;
}

} // namespace neko::graphics
