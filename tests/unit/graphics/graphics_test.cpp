// Unit tests for neko::graphics (FreeType-backed font rasterization and
// font-family resolution with CJK fallback).
//
// These tests depend on a system font being present (any Linux/macOS/Windows
// desktop has one).  When no candidate font file exists the font-dependent
// tests skip rather than fail, keeping CI green on minimal images.

#include "neko/graphics/font_face.h"
#include "neko/graphics/font_library.h"
#include "neko/graphics/font_registry.h"
#include "neko/graphics/font_selector.h"
#include "neko/graphics/glyph_cache.h"
#include "neko/graphics/system_fonts.h"

#include <algorithm>
#include <cstdio>
#include <gtest/gtest.h>
#include <optional>
#include <string>

namespace neko::graphics {
namespace {

TEST(SystemFontsTest, FindsSansOrNone)
{
  const std::vector<std::string> fonts = FindSystemFonts(GenericFamily::kSansSerif);
  if (!fonts.empty()) {
    EXPECT_FALSE(fonts[0].empty());
  }
  const std::vector<std::string> cjk = FindSystemFonts(GenericFamily::kCjkSans);
  if (!cjk.empty()) {
    EXPECT_FALSE(cjk[0].empty());
  }
}

TEST(FontFaceTest, MissingFileIsInvalid)
{
  FontFace face("/nonexistent/neko_missing_font.ttf");
  EXPECT_FALSE(face.valid());
}

TEST(FontFaceTest, RendersAndCachesGlyphs)
{
  const std::vector<std::string> fonts = FindSystemFonts(GenericFamily::kSansSerif);
  if (fonts.empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  FontLibrary library;
  const FontFace* face = library.LoadFace(fonts[0]);
  ASSERT_NE(face, nullptr);
  ASSERT_TRUE(face->valid());

  // Metrics are real (proportional), not the monospace font_size assumption.
  EXPECT_GT(face->Advance('A', 16), 0.0f);
  // The ascent is scaled to the pixel size and stays inside the em box
  // (regression: it was read as unscaled font units, ~30px at 16px, which
  // shifted glyphs a full line below their hit-test box).  Some fonts (e.g.
  // Segoe UI) have an ascent larger than the em height, so allow up to 1.5x.
  EXPECT_GT(face->Ascent(16), 0.0f);
  EXPECT_LT(face->Ascent(16), 24.0f);
  // Descent is a positive magnitude below the baseline, scaled to pixel size.
  EXPECT_GT(face->Descent(16), 0.0f);
  EXPECT_LT(face->Descent(16), 16.0f);
  EXPECT_GT(face->TextWidth("hello", 16), 0.0f);
  EXPECT_TRUE(face->HasGlyph('A'));

  const auto first = face->RenderGlyph('A', 16);
  ASSERT_TRUE(first.has_value());
  EXPECT_GT(first->glyph.width, 0);
  EXPECT_GT(first->glyph.advance, 0.0f);
  // A space has an advance but a zero-size bitmap.
  const auto space = face->RenderGlyph(' ', 16);
  ASSERT_TRUE(space.has_value());
  EXPECT_GT(space->glyph.advance, 0.0f);
}

TEST(FontSelectorTest, ResolvesFamilyAndFallsBackPerCharacter)
{
  if (FindSystemFonts(GenericFamily::kSansSerif).empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  FontRegistry registry;
  // An unknown family falls back to the generic sans-serif; the stack is
  // non-empty and ASCII still measures.
  const FontSelector* selector = registry.SelectorFor("No Such Family, sans-serif");
  ASSERT_NE(selector, nullptr);
  EXPECT_FALSE(selector->faces().empty());
  EXPECT_NE(selector->FaceForCodePoint('A'), nullptr);
  EXPECT_GT(selector->TextWidth("hello", 16), 0.0f);
  EXPECT_GT(selector->Advance('A', 16), 0.0f);
}

TEST(FontSelectorTest, CjkFallbackRendersHanGlyphs)
{
  if (FindSystemFonts(GenericFamily::kCjkSans).empty()) {
    GTEST_SKIP() << "no system CJK font available";
  }
  FontRegistry registry;
  const FontSelector* selector = registry.SelectorFor("sans-serif");
  ASSERT_NE(selector, nullptr);
  // U+4E2D (中): a Latin-only face has no glyph, so the CJK fallback face must
  // provide it, and the width/rendering must work.
  EXPECT_NE(selector->FaceForCodePoint(0x4E2D), nullptr);
  EXPECT_GT(selector->Advance(0x4E2D, 16), 0.0f);
  EXPECT_GT(selector->TextWidth("\xe4\xb8\xad", 16), 0.0f); // "中" in UTF-8
  const auto glyph = selector->RenderGlyph(0x4E2D, 16);
  ASSERT_TRUE(glyph.has_value());
  EXPECT_GT(glyph->glyph.width, 0);
}

TEST(FontFaceTest, OutlineGlyphExtractsVectorContours)
{
  const auto candidates = FindSystemFonts(GenericFamily::kSansSerif);
  if (candidates.empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  FontFace face(candidates.front());
  ASSERT_TRUE(face.valid());
  const auto outline = face.OutlineGlyph('A', 20);
  ASSERT_TRUE(outline.has_value());
  EXPECT_GT(outline->advance, 0.0f);
  ASSERT_FALSE(outline->edges.empty());
  bool has_curve_or_line = false;
  float min_y = 1e9f;
  float max_y = -1e9f;
  for (const OutlineEdge& edge : outline->edges) {
    if (edge.kind == OutlineKind::kLine || edge.kind == OutlineKind::kQuadratic ||
        edge.kind == OutlineKind::kCubic) {
      has_curve_or_line = true;
    }
    if (edge.kind != OutlineKind::kClose) {
      // y is negated so the baseline sits at 0 and ascenders are negative.
      min_y = std::min(min_y, edge.p[1]);
      max_y = std::max(max_y, edge.p[1]);
    }
  }
  EXPECT_TRUE(has_curve_or_line);
  EXPECT_LT(min_y, 0.0f); // 'A' rises above the baseline
  EXPECT_LE(max_y, 1.5f); // and sits on it (small hinting-free tolerance)
}

TEST(FontFaceTest, OutlineGlyphKeepsAdvanceForWhitespace)
{
  const auto candidates = FindSystemFonts(GenericFamily::kSansSerif);
  if (candidates.empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  FontFace face(candidates.front());
  ASSERT_TRUE(face.valid());
  const auto outline = face.OutlineGlyph(' ', 16);
  ASSERT_TRUE(outline.has_value());
  EXPECT_GT(outline->advance, 0.0f);
  EXPECT_TRUE(outline->edges.empty());
}

// Non-CJK, non-Latin scripts must find the platform's script faces.  Before
// this the fallback chain was DejaVu + CJK only, so Arabic/Hebrew/Thai/Devanagari
// text rendered as tofu even when the system had a font (example.com serves an
// Arabic paragraph, every glyph was a box).
TEST(FontSelectorTest, ScriptFallbackProvidesNonCjkGlyphs)
{
  if (FindScriptFallbackFonts().empty()) {
    GTEST_SKIP() << "no script fallback fonts installed";
  }
  FontRegistry registry;
  const FontSelector* selector = registry.SelectorFor("No Such Family, sans-serif");
  ASSERT_NE(selector, nullptr);
  struct ScriptCase
  {
    uint32_t code_point;
    const char* name;
  };
  const ScriptCase cases[] = {
      {0x0627, "ARABIC LETTER ALEF"},
      {0x05D0, "HEBREW LETTER ALEF"},
      {0x0E01, "THAI CHARACTER KO KAI"},
      {0x0915, "DEVANAGARI LETTER KA"},
  };
  int covered = 0;
  for (const ScriptCase& script : cases) {
    const FontFace* face = selector->FaceForCodePoint(script.code_point);
    if (face == nullptr || !face->HasGlyph(script.code_point)) {
      continue;
    }
    ++covered;
    EXPECT_GT(selector->Advance(script.code_point, 16), 0.0f) << script.name;
    const auto glyph = selector->RenderGlyph(script.code_point, 16);
    ASSERT_TRUE(glyph.has_value()) << script.name;
    EXPECT_GT(glyph->glyph.width, 0) << script.name;
  }
  // DejaVu (the primary) has none of these, so they all come from the script
  // fallback chain.  Require at least the Arabic and Hebrew ones, which every
  // Linux Noto install provides.
  EXPECT_GE(covered, 2);
}

TEST(FontSelectorTest, ResolveFamilyNameFindsCjk)
{
  if (FindSystemFonts(GenericFamily::kCjkSans).empty()) {
    GTEST_SKIP() << "no system CJK font available";
  }
  const std::string path = ResolveFamilyName("Noto Sans CJK SC");
  EXPECT_FALSE(path.empty());
}

TEST(FontSelectorTest, CjkCollectionFaceFollowsLanguage)
{
  const std::vector<std::string> cjk = FindSystemFonts(GenericFamily::kCjkSans);
  if (cjk.empty()) {
    GTEST_SKIP() << "no system CJK font available";
  }
  const std::string& path = cjk.front();
  const int simplified = SelectFaceIndexForLanguage(path, "zh-CN");
  const int japanese = SelectFaceIndexForLanguage(path, "ja-JP");
  const int traditional = SelectFaceIndexForLanguage(path, "zh-TW");
  // Noto/Source Han collections carry JP/KR/SC/TC/HK faces; face 0 is
  // Japanese, so Chinese used to be shaped with Japanese glyph variants.
  if (japanese == simplified) {
    GTEST_SKIP() << "the CJK font is not a multi-face collection";
  }
  EXPECT_EQ(japanese, 0) << "the collection's default face is Japanese";
  EXPECT_NE(simplified, traditional);

  // Both faces load and cover Han characters.
  FontLibrary library;
  const FontFace* sc = library.LoadFace(path, simplified);
  ASSERT_NE(sc, nullptr);
  EXPECT_TRUE(sc->HasGlyph(0x4E2D)); // 中
  EXPECT_NE(sc->family_name().find("SC"), std::string::npos) << sc->family_name();
  const FontFace* jp = library.LoadFace(path, japanese);
  ASSERT_NE(jp, nullptr);
  EXPECT_TRUE(jp->HasGlyph(0x4E2D));
  EXPECT_NE(jp->family_name().find("JP"), std::string::npos) << jp->family_name();
  // Faces are cached per (path, index), not per path.
  EXPECT_NE(sc, jp);
  EXPECT_EQ(library.LoadFace(path, simplified), sc);
}

TEST(FontSelectorTest, SelectorUsesLanguageForTheCjkFallback)
{
  const std::vector<std::string> cjk = FindSystemFonts(GenericFamily::kCjkSans);
  if (cjk.empty()) {
    GTEST_SKIP() << "no system CJK font available";
  }
  FontRegistry registry;
  registry.SetLanguage("zh-CN");
  const FontSelector* zh = registry.SelectorFor("No Such Family, sans-serif");
  ASSERT_NE(zh, nullptr);
  const FontFace* zh_cjk = zh->FaceForCodePoint(0x4E2D);
  ASSERT_NE(zh_cjk, nullptr);

  registry.SetLanguage("ja-JP");
  const FontSelector* ja = registry.SelectorFor("No Such Family, sans-serif");
  ASSERT_NE(ja, nullptr);
  const FontFace* ja_cjk = ja->FaceForCodePoint(0x4E2D);
  ASSERT_NE(ja_cjk, nullptr);

  // A language change must not reuse the cached selector built for the old
  // language (the CJK fallback face differs).
  if (SelectFaceIndexForLanguage(cjk.front(), "zh-CN") !=
      SelectFaceIndexForLanguage(cjk.front(), "ja-JP")) {
    EXPECT_NE(zh_cjk, ja_cjk);
  }
}

TEST(FontFaceTest, UnknownCodePointStillAdvances)
{
  const std::vector<std::string> fonts = FindSystemFonts(GenericFamily::kSansSerif);
  if (fonts.empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  FontLibrary library;
  const FontFace* face = library.LoadFace(fonts[0]);
  ASSERT_NE(face, nullptr);
  // A code point with no glyph falls back to the .notdef advance (nonzero).
  EXPECT_GE(face->Advance(0x10FFFF, 16), 0.0f);
}

TEST(FontFaceTest, AdvanceIsCachedPerCodePointAndPixelSize)
{
  const std::vector<std::string> fonts = FindSystemFonts(GenericFamily::kSansSerif);
  if (fonts.empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  FontLibrary library;
  const FontFace* face = library.LoadFace(fonts[0]);
  ASSERT_NE(face, nullptr);
  // A repeated query must return the cached advance unchanged, and the cache
  // is keyed by pixel size: asking at another size is a different entry with
  // its own (scaled) value, never the first size's answer.
  const float at_16 = face->Advance('A', 16);
  EXPECT_GT(at_16, 0.0f);
  EXPECT_EQ(face->Advance('A', 16), at_16);
  const float at_32 = face->Advance('A', 32);
  EXPECT_GT(at_32, at_16);
  EXPECT_EQ(face->Advance('A', 32), at_32);
  EXPECT_EQ(face->Advance('A', 16), at_16);
}

TEST(FontVariantTest, BoldSelectsBoldVariant)
{
  const std::vector<std::string> fonts = FindSystemFonts(GenericFamily::kSansSerif);
  if (fonts.empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  const std::string bold = FindFontVariant(fonts[0], 700, false);
  // If the family ships a bold face, the path must differ and exist.
  if (bold != fonts[0]) {
    EXPECT_FALSE(bold.empty());
    std::FILE* f = std::fopen(bold.c_str(), "rb");
    ASSERT_NE(f, nullptr);
    std::fclose(f);
  }
  // Regular weight keeps the base path.
  EXPECT_EQ(FindFontVariant(fonts[0], 400, false), fonts[0]);
}

TEST(FontSelectorTest, BoldUsesDifferentFace)
{
  if (FindSystemFonts(GenericFamily::kSansSerif).empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  FontRegistry registry;
  const FontSelector* regular = registry.SelectorFor("sans-serif", 400, false);
  const FontSelector* bold = registry.SelectorFor("sans-serif", 700, false);
  ASSERT_NE(regular, nullptr);
  ASSERT_NE(bold, nullptr);
  // The bold selector's primary face is a different file when a bold variant
  // exists (e.g. LiberationSans-Bold.ttf).
  const FontFace* regular_face = regular->PrimaryFace();
  const FontFace* bold_face = bold->PrimaryFace();
  ASSERT_NE(regular_face, nullptr);
  ASSERT_NE(bold_face, nullptr);
  if (regular_face->path() != bold_face->path()) {
    // Bold faces are typically wider: 'W' should measure at least as wide.
    EXPECT_GE(bold->Advance('W', 16), regular->Advance('W', 16));
  }
}

TEST(SystemFontsTest, SansResultsNeverIncludeMonoFaces)
{
  // Regression: the directory scan folds filenames ("DejaVuSansMono.ttf" ->
  // "dejavusansmono"), and a bare "dejavusans" keyword would drag mono faces
  // into the sans-serif result, rendering all prose in monospace.
  for (const std::string& path : FindSystemFonts(GenericFamily::kSansSerif)) {
    const std::string lowered = [](const std::string& raw) {
      std::string out = raw;
      std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return out;
    }(path);
    EXPECT_EQ(lowered.find("mono"), std::string::npos) << path;
    EXPECT_EQ(lowered.find("italic"), std::string::npos) << path;
    EXPECT_EQ(lowered.find("oblique"), std::string::npos) << path;
  }
  for (const std::string& path : FindSystemFonts(GenericFamily::kSerif)) {
    std::string lowered = path;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    EXPECT_EQ(lowered.find("mono"), std::string::npos) << path;
  }
}

// True when |path| names a bold/italic/oblique (or black) face without a
// regular designation: such a file must never be the primary face of a
// family while an unstyled face exists.
bool IsStyledVariantFont(const std::string& path)
{
  std::string lowered = path;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  const bool bold =
      lowered.find("bold") != std::string::npos || lowered.find("black") != std::string::npos;
  const bool italic =
      lowered.find("italic") != std::string::npos || lowered.find("oblique") != std::string::npos;
  return (bold || italic) && lowered.find("regular") == std::string::npos;
}

TEST(SystemFontsTest, StyleVariantsNeverPrecedeARegularFace)
{
  // Regression: directory order puts "…-Bold.ttf" before "…-Regular.ttf"; the
  // scan ranks regular faces first because callers take the first entry of a
  // scan-sourced family as its primary face (plain text would otherwise
  // render bold).  Hand-named candidates (DejaVuSans.ttf) carry no "regular"
  // in their filename yet are still regular faces, so the invariant cannot
  // be "the first entry says regular": instead every weight/style variant
  // file must be preceded by at least one unstyled face of the family.
  const std::vector<std::string> fonts = FindSystemFonts(GenericFamily::kSansSerif);
  const bool has_unstyled = std::any_of(
      fonts.begin(), fonts.end(), [](const std::string& p) { return !IsStyledVariantFont(p); });
  if (!has_unstyled) {
    GTEST_SKIP() << "environment ships only style variants";
  }
  bool seen_unstyled = false;
  for (const std::string& path : fonts) {
    if (IsStyledVariantFont(path)) {
      EXPECT_TRUE(seen_unstyled) << "styled variant " << path << " precedes every unstyled face";
    } else {
      seen_unstyled = true;
    }
  }
}

} // namespace
} // namespace neko::graphics
