#include "neko/graphics/system_fonts.h"

#include "neko/platform/fs.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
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

// System-wide font directory roots scanned by ScanFontDirectories.
std::vector<std::string> SystemFontRoots()
{
  return {"/usr/share/fonts", "/usr/local/share/fonts"};
}

// Ranks a matched font filename by its weight/style suffix so regular faces
// sort before bold/italic/display variants: the caller takes the first entry
// as the family's primary face, and plain directory order puts
// "LiberationSans-Bold.ttf" before "LiberationSans-Regular.ttf".
int StyleRank(const std::string& folded)
{
  const bool bold = NameMatches(folded, "bold") || NameMatches(folded, "black");
  const bool italic = NameMatches(folded, "italic") || NameMatches(folded, "oblique");
  if (NameMatches(folded, "regular")) {
    return bold ? 4 : italic ? 4 : 0;
  }
  if (NameMatches(folded, "light") || NameMatches(folded, "thin") ||
      NameMatches(folded, "condensed") || NameMatches(folded, "narrow")) {
    return 5;
  }
  if (!bold && !italic) {
    return 1; // unadorned (e.g. variable-font defaults, "Book").
  }
  if (bold && !italic) {
    return 2;
  }
  if (italic && !bold) {
    return 3;
  }
  return 4; // bold italic / bold oblique.
}

// Depth-limited recursive scan of |roots| for font files whose folded filename
// contains one of |keywords| (also folded) and none of |exclusions|.  The
// first keyword that matches anything wins its whole match set (stable order
// regardless of filesystem ordering), with regular faces ranked first inside
// the set -- without this scan, distro-specific directory layouts (Debian's
// truetype/, Fedora's <pkg>-fonts/ packages, Arch's noto-cjk/ ...) each
// needed their own hand-maintained path list.  Returns candidate paths in
// preference order.
std::vector<std::string> ScanFontDirectories(const std::vector<std::string>& roots,
                                             const std::vector<std::string>& keywords,
                                             const std::vector<std::string_view>& exclusions)
{
  constexpr int kMaxDepth = 4; // <root>/<pkg>/<sub>/<file> plus slack.
  std::vector<std::string> found;
  for (const std::string_view keyword : keywords) {
    // Depth-first worklist of (directory, depth).
    std::vector<std::pair<std::string, int>> pending;
    for (const std::string& root : roots) {
      pending.emplace_back(root, 0);
    }
    while (!pending.empty()) {
      const auto [dir, depth] = pending.back();
      pending.pop_back();
      const auto listing = platform::ListDirectory(dir);
      if (!listing.has_value()) {
        continue; // unreadable or absent root: skip silently.
      }
      for (const platform::DirEntry& entry : listing.value()) {
        const std::string child = dir + "/" + entry.name;
        if (entry.kind == platform::DirEntry::Kind::kDirectory) {
          if (depth + 1 < kMaxDepth) {
            pending.emplace_back(child, depth + 1);
          }
          continue;
        }
        if (entry.kind != platform::DirEntry::Kind::kFile) {
          continue;
        }
        // Font files only: .ttf/.otf/.ttc suffix on the raw filename (Fold
        // strips the dot, so the suffix check must happen on |entry.name|).
        const std::string name_lower = [](const std::string& raw) {
          std::string out = raw;
          std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
          });
          return out;
        }(entry.name);
        if (name_lower.size() < 4) {
          continue;
        }
        const std::string_view suffix =
            std::string_view(name_lower).substr(name_lower.size() - 4);
        if (suffix != ".ttf" && suffix != ".otf" && suffix != ".ttc") {
          continue;
        }
        const std::string& lowered = Fold(entry.name);
        if (std::any_of(exclusions.begin(),
                        exclusions.end(),
                        [&lowered](std::string_view ex) { return NameMatches(lowered, ex); })) {
          continue;
        }
        if (NameMatches(lowered, keyword)) {
          found.push_back(child);
        }
      }
    }
    if (!found.empty()) {
      // Regular faces first: the primary face is taken from the head of the
      // result (see StyleRank).
      std::stable_sort(found.begin(), found.end(), [](const std::string& a, const std::string& b) {
        return StyleRank(Fold(a)) < StyleRank(Fold(b));
      });
      break; // highest-priority keyword with matches decides the result.
    }
  }
  return found;
}

// File-name keywords per generic family, in preference order, and substrings
// that disqualify a match.  Keeping these folded and lowercased lets the scan
// match packaged filenames across distros (DejaVuSans.ttf, LiberationSans-
// Regular.ttf, NotoSansCJK-Regular.ttc, NotoSansCJK-VF.ttf, ...).
struct FamilyProbe
{
  std::vector<std::string_view> keywords;
  std::vector<std::string_view> exclusions;
};

FamilyProbe FamilyKeywords(GenericFamily family)
{
  // Mono/italic/oblique files must never satisfy a sans/serif request: the
  // folded filename of DejaVuSansMono.ttf still contains "dejavusans".
  static const std::vector<std::string_view> kProseExclusions = {
      "mono", "italic", "oblique", "narrow", "condensed"};
  switch (family) {
  case GenericFamily::kSansSerif:
    return {{"dejavusans",
             "liberationsans",
             "notosans",
             "carlito",
             "opensans",
             "firasans",
             "adwaitasans",
             "sourcehansans"},
            kProseExclusions};
  case GenericFamily::kSerif:
    return {{"dejavuserif", "liberationserif", "notoserif", "sourcehanserif"},
            kProseExclusions};
  case GenericFamily::kMonospace:
    return {{"dejavusansmono",
             "liberationmono",
             "notosansmono",
             "jetbrainsmono",
             "firacode",
             "sourcecodepro",
             "adwaitamono",
             "victormono"},
            {}};
  case GenericFamily::kCjkSans:
    // Chinese/Japanese/Korean faces first; droid's fallback covers CJK too.
    return {{"notosanscjk",
             "sourcehansans",
             "sourcehanserif",
             "notoserifcjk",
             "wqymicrohei",
             "wqyzenhei",
             "droidsansfallback",
             "uming",
             "ukai"},
            {"mono"}};
  }
  return {{}, {}};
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
  // Distro-agnostic sweep of the system font roots: catches every layout the
  // hand-written list above does not cover (Fedora's <pkg>-fonts/ packages,
  // Arch's noto-cjk/, Nix, /usr/local, ...).  The known-name probes above
  // keep priority; this only fills in what they missed.
  const FamilyProbe probe = FamilyKeywords(family);
  const std::vector<std::string> keywords(probe.keywords.begin(), probe.keywords.end());
  for (const std::string& path : ScanFontDirectories(SystemFontRoots(), keywords,
                                                     probe.exclusions)) {
    if (std::find(found.begin(), found.end(), path) == found.end()) {
      found.push_back(path);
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
  // Distro-agnostic sweep: derive the folded keyword ("NotoSansArabic-
  // Regular.ttf" -> "notosansarabic") from each wanted file name and scan the
  // system roots for any packaged variant of it.  Keywords own their bytes
  // (Fold returns temporaries; a borrowed view would dangle).
  std::vector<std::string> keywords;
  keywords.reserve(std::size(kFiles));
  for (const char* file : kFiles) {
    std::string folded = Fold(file);
    if (folded.size() > 7 && folded.substr(folded.size() - 7) == "regular") {
      folded.resize(folded.size() - 7);
    }
    keywords.push_back(std::move(folded));
  }
  for (const std::string& path : ScanFontDirectories(SystemFontRoots(), keywords, {"mono"})) {
    if (std::find(found.begin(), found.end(), path) == found.end()) {
      found.push_back(path);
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
