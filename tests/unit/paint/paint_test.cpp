#include "neko/base/thread_pool.h"
#include "neko/dom/query.h"
#include "neko/graphics/font_registry.h"
#include "neko/graphics/font_selector.h"
#include "neko/graphics/system_fonts.h"
#include "neko/html/parser.h"
#include "neko/image/image.h"
#include "neko/image/svg_decoder.h"
#include "neko/layout/layout_tree.h"
#include "neko/paint/painter.h"
#include "neko/paint/rasterizer.h"
#include "neko/paint/svg_text_shaper.h"
#include "neko/style/style_engine.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace neko::paint {
namespace {

css::Color Pixel(const Rasterizer& image, int x, int y)
{
  const std::size_t offset =
      (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width()) +
       static_cast<std::size_t>(x)) *
      4;
  return css::Color{image.pixels()[offset],
                    image.pixels()[offset + 1],
                    image.pixels()[offset + 2],
                    image.pixels()[offset + 3]};
}

TEST(RasterizerTest, FillRect)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.FillRect(2, 2, 10, 10, css::Color{255, 0, 0, 255});
  image.Rasterize(list);

  EXPECT_EQ(Pixel(image, 5, 5), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Pixel(image, 0, 0), (css::Color{255, 255, 255, 255}));
  EXPECT_EQ(Pixel(image, 15, 15), (css::Color{255, 255, 255, 255}));
}

TEST(RasterizerTest, BoxShadowSharpUsesOffsetAndSpread)
{
  Rasterizer image(40, 40);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  // No blur: shape = border box (10,10 16x16) offset by (4,4), spread 4 ->
  // (10,10)-(34,34).
  list.DrawBoxShadow(10, 10, 16, 16, 0, 4, 4, 0, 4, css::Color{0, 0, 0, 255});
  image.Rasterize(list);

  EXPECT_EQ(Pixel(image, 20, 20), (css::Color{0, 0, 0, 255})) << "inside the shadow shape";
  EXPECT_EQ(Pixel(image, 32, 32), (css::Color{0, 0, 0, 255})) << "spread reaches the edge";
  EXPECT_EQ(Pixel(image, 8, 8), (css::Color{255, 255, 255, 255})) << "outside the offset box";
  EXPECT_EQ(Pixel(image, 36, 36), (css::Color{255, 255, 255, 255}));
}

TEST(RasterizerTest, BoxShadowWithZeroOffsetRingsTheBox)
{
  Rasterizer image(40, 40);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.DrawBoxShadow(15, 15, 10, 10, 0, 0, 0, 6, 0, css::Color{0, 0, 0, 255});
  image.Rasterize(list);

  // Centred shadow: symmetric around the box, fading with distance.
  const css::Color near_top = Pixel(image, 20, 11);
  const css::Color far_top = Pixel(image, 20, 6);
  EXPECT_LT(near_top.r, far_top.r);
  EXPECT_LT(far_top.r, 255);
  // The shape is symmetric: mirror pixels (box centred at 20,20) agree.
  EXPECT_EQ(Pixel(image, 20, 11).r, Pixel(image, 20, 28).r);
  EXPECT_EQ(Pixel(image, 11, 20).r, Pixel(image, 28, 20).r);
}

TEST(RasterizerTest, BlurredBoxShadowMatchesFullRasterAcrossNarrowBands)
{
  DisplayList list;
  list.DrawBoxShadow(20, 20, 24, 24, 4, 0, 0, 10, 0, css::Color{0, 0, 0, 180});
  Rasterizer full(64, 64);
  full.Clear(css::Color{255, 255, 255, 255});
  full.Rasterize(list);

  // Each blur pass needs samples beyond the rows being repainted.
  Rasterizer bands(64, 64);
  bands.Clear(css::Color{255, 255, 255, 255});
  for (int y = 0; y < bands.height(); y += 8) {
    bands.SetVisibleBand(y, y + 8);
    bands.Rasterize(list);
  }
  EXPECT_EQ(bands.pixels(), full.pixels());
}

TEST(RasterizerTest, BlurredBoxShadowReachesViewportFromOutside)
{
  DisplayList list;
  // The nearest edge is more than one blur pass (5px) below the viewport.
  list.DrawBoxShadow(20, 46, 24, 24, 0, 0, 0, 10, 0, css::Color{0, 0, 0, 255});
  Rasterizer image(64, 40);
  image.Clear(css::Color{255, 255, 255, 255});
  image.Rasterize(list);
  EXPECT_LT(Pixel(image, 32, 39).r, 255);
  EXPECT_EQ(Pixel(image, 32, 30).r, 255);
}

TEST(RasterizerTest, BlurredBoxShadowMatchesAcrossOverlappingViewports)
{
  // The shadow source crosses the bottom of the first viewport and the top
  // of the second. Offscreen samples still contribute to the shared rows.
  DisplayList list;
  list.DrawBoxShadow(20, 20, 24, 24, 4, 0, 0, 10, 0, css::Color{0, 0, 0, 180});
  Rasterizer before(64, 40);
  before.Clear(css::Color{255, 255, 255, 255});
  before.Rasterize(list);
  Rasterizer after(64, 40);
  after.Clear(css::Color{255, 255, 255, 255});
  constexpr int scroll = 24;
  after.SetScrollOffset(scroll);
  after.Rasterize(list);

  for (int y = scroll; y < before.height(); ++y) {
    for (int x = 0; x < before.width(); ++x) {
      ASSERT_EQ(Pixel(before, x, y), Pixel(after, x, y - scroll))
          << "document pixel (" << x << ", " << y << ")";
    }
  }
}

TEST(RasterizerTest, SetScrollOffset)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.FillRect(2, 2, 10, 10, css::Color{255, 0, 0, 255});
  image.SetScrollOffset(5.0f);
  image.Rasterize(list);

  // The rect (y=2..12) shifts up by 5 to y=-3..7, i.e. visible at y=0..6.
  EXPECT_EQ(Pixel(image, 5, 1), (css::Color{255, 0, 0, 255}));     // newly revealed top
  EXPECT_EQ(Pixel(image, 5, 9), (css::Color{255, 255, 255, 255})); // scrolled-out bottom
}

TEST(RasterizerTest, SetScrollOffsetClipsScrolledOutContent)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.FillRect(0, 0, 20, 20, css::Color{255, 0, 0, 255});
  image.SetScrollOffset(40.0f); // fully scrolled out
  image.Rasterize(list);
  EXPECT_EQ(Pixel(image, 10, 10), (css::Color{255, 255, 255, 255}));
}

TEST(RasterizerTest, PushPopClipRestrictsFills)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  // A red rect that overflows the clip (10..14) on all sides.
  list.PushClip(4, 4, 12, 12);
  list.FillRect(0, 0, 20, 20, css::Color{255, 0, 0, 255});
  list.PopClip();
  image.Rasterize(list);

  EXPECT_EQ(Pixel(image, 10, 10), (css::Color{255, 0, 0, 255}));     // inside clip
  EXPECT_EQ(Pixel(image, 2, 2), (css::Color{255, 255, 255, 255}));   // outside clip
  EXPECT_EQ(Pixel(image, 17, 17), (css::Color{255, 255, 255, 255})); // outside clip
}

TEST(RasterizerTest, NestedClipsIntersect)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.PushClip(2, 2, 16, 16);
  list.PushClip(6, 6, 8, 8);
  list.FillRect(0, 0, 20, 20, css::Color{255, 0, 0, 255});
  list.PopClip();
  list.PopClip();
  image.Rasterize(list);

  EXPECT_EQ(Pixel(image, 8, 8), (css::Color{255, 0, 0, 255}));       // inside both clips
  EXPECT_EQ(Pixel(image, 4, 4), (css::Color{255, 255, 255, 255}));   // only outer clip
  EXPECT_EQ(Pixel(image, 14, 14), (css::Color{255, 255, 255, 255})); // only outer clip
}

TEST(RasterizerTest, AlphaBlend)
{
  Rasterizer image(10, 10);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  // 50% red over white -> ~(255, 128, 128).
  list.FillRect(0, 0, 10, 10, css::Color{255, 0, 0, 128});
  image.Rasterize(list);
  const css::Color p = Pixel(image, 5, 5);
  EXPECT_GE(p.r, 200);
  EXPECT_LE(p.g, 160);
  EXPECT_LE(p.b, 160);
}

// Group opacity composites the group as ONE unit: two overlapping opaque
// black boxes at opacity .5 fade ONCE.  Per-command alpha would darken the
// overlap twice (gray ~64 instead of ~127).
TEST(RasterizerTest, GroupOpacityCompositesAsOneUnit)
{
  Rasterizer image(60, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.PushGroup(0.5f);
  list.FillRect(0, 0, 30, 20, css::Color{0, 0, 0, 255});
  list.FillRect(20, 0, 30, 20, css::Color{0, 0, 0, 255});
  list.PopGroup();
  image.Rasterize(list);

  const css::Color single = Pixel(image, 5, 10);   // covered by one box
  const css::Color overlap = Pixel(image, 25, 10); // covered by both
  const css::Color outside = Pixel(image, 55, 10); // covered by neither
  // The overlap is faded exactly as much as the single coverage.
  EXPECT_EQ(single, overlap);
  EXPECT_EQ(outside, (css::Color{255, 255, 255, 255}));
  // 0.5 black over white: ~127 gray (integer fixed-point blending).
  EXPECT_NEAR(static_cast<float>(single.r), 127.0f, 2.0f);
}

// Nested groups multiply: opacity .5 containing opacity .5 = .25 overall.
TEST(RasterizerTest, NestedGroupsMultiplyAlphas)
{
  Rasterizer image(10, 10);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.PushGroup(0.5f);
  list.FillRect(0, 0, 5, 10, css::Color{0, 0, 0, 255});
  list.PushGroup(0.5f);
  list.FillRect(5, 0, 5, 10, css::Color{0, 0, 0, 255});
  list.PopGroup();
  list.PopGroup();
  image.Rasterize(list);

  const css::Color outer = Pixel(image, 2, 5); // .5 black over white
  const css::Color inner = Pixel(image, 7, 5); // .25 black over white
  EXPECT_NEAR(static_cast<float>(outer.r), 127.0f, 2.0f);
  EXPECT_NEAR(static_cast<float>(inner.r), 191.0f, 2.0f);
  EXPECT_GT(inner.r, outer.r);
}

// A group alpha of 1 draws normally, 0 draws nothing.
TEST(RasterizerTest, GroupOpacityEdgeAlphas)
{
  Rasterizer image(10, 10);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.PushGroup(1.0f);
  list.FillRect(0, 0, 5, 10, css::Color{0, 0, 0, 255});
  list.PopGroup();
  list.PushGroup(0.0f);
  list.FillRect(5, 0, 5, 10, css::Color{0, 0, 0, 255});
  list.PopGroup();
  image.Rasterize(list);
  EXPECT_EQ(Pixel(image, 2, 5), (css::Color{0, 0, 0, 255}));
  EXPECT_EQ(Pixel(image, 7, 5), (css::Color{255, 255, 255, 255}));
}

// Clipping established outside the group still constrains its content, and a
// clip pushed inside the group is released with the group.
TEST(RasterizerTest, GroupRespectsEnclosingClip)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.PushClip(0, 0, 10, 20);
  list.PushGroup(0.5f);
  list.FillRect(0, 0, 20, 20, css::Color{0, 0, 0, 255});
  list.PushClip(0, 0, 20, 5);
  list.FillRect(0, 0, 20, 20, css::Color{255, 0, 0, 255});
  list.PopClip();
  list.PopGroup();
  list.PopClip();
  list.FillRect(15, 15, 5, 5, css::Color{0, 0, 255, 255});
  image.Rasterize(list);

  EXPECT_EQ(Pixel(image, 15, 15), (css::Color{0, 0, 255, 255}));     // after the group
  EXPECT_EQ(Pixel(image, 12, 12), (css::Color{255, 255, 255, 255})); // outside clip
  // Red at .5 over white is (255, 127, 127): the R channel stays 255, so the
  // fade shows in G/B.
  const css::Color faded = Pixel(image, 5, 2);
  EXPECT_EQ(faded.r, 255);
  EXPECT_NEAR(static_cast<float>(faded.g), 127.0f, 2.0f);
  EXPECT_NEAR(static_cast<float>(faded.b), 127.0f, 2.0f);
}

// The parallel/banded path must rasterize groups identically to the serial
// path (the group offscreen mirrors the band geometry byte for byte).
TEST(RasterizerTest, GroupOpacityMatchesAcrossSerialAndParallel)
{
  DisplayList list;
  list.PushGroup(0.5f);
  list.FillRect(0, 0, 120, 90, css::Color{0, 0, 0, 255});
  list.FillRect(30, 20, 60, 40, css::Color{200, 40, 40, 255});
  list.PushGroup(0.5f);
  list.FillRect(10, 10, 40, 40, css::Color{0, 0, 255, 255});
  list.PopGroup();
  list.PopGroup();

  Rasterizer serial(120, 90);
  serial.Clear(css::Color{255, 255, 255, 255});
  serial.Rasterize(list);

  Rasterizer parallel(120, 90);
  parallel.Clear(css::Color{255, 255, 255, 255});
  base::ThreadPool pool(4);
  parallel.RasterizeParallel(list, pool, /*min_band_height=*/16);

  EXPECT_EQ(serial.pixels(), parallel.pixels());
}

// The only visible draw is a nested group. Its first write must reach both
// offscreen buffers and then the correct rows in the destination band.
TEST(RasterizerTest, NestedGroupRepaintsOnlyTheVisibleRowsAfterScroll)
{
  DisplayList list;
  list.PushGroup(0.5f);
  list.DrawText(0, 300, "offscreen", 16, css::Color{0, 0, 0, 255});
  list.PushGroup(0.5f);
  list.FillRect(0, 50, 16, 20, css::Color{0, 0, 0, 255});
  list.PopGroup();
  list.PopGroup();

  Rasterizer image(16, 48);
  image.Clear(css::Color{255, 255, 255, 255});
  image.SetScrollOffset(30);
  image.SetVisibleBand(22, 28);
  base::ThreadPool pool(4);
  image.RasterizeParallel(list, pool, /*min_band_height=*/4);
  for (int y = 0; y < image.height(); ++y) {
    EXPECT_EQ(Pixel(image, 5, y).r, y >= 22 && y < 28 ? 191 : 255) << y;
  }
}

// A fixed subtree is viewport-pinned: between kPushFixed/kPopFixed the scroll
// shift is suspended, so the content draws at its laid-out screen position
// while ordinary content scrolls away.
TEST(RasterizerTest, FixedRangeIgnoresScrollOffset)
{
  DisplayList list;
  list.FillRect(0, 0, 10, 10, css::Color{255, 0, 0, 255}); // normal content
  list.PushFixed();
  list.FillRect(0, 20, 10, 10, css::Color{0, 0, 255, 255}); // pinned content
  list.PopFixed();

  Rasterizer image(10, 50);
  image.Clear(css::Color{255, 255, 255, 255});
  image.SetScrollOffset(30);
  image.Rasterize(list);

  // The normal rect scrolled off the top; the fixed one is still at y=20.
  EXPECT_EQ(Pixel(image, 5, 20), (css::Color{0, 0, 255, 255}));
  EXPECT_EQ(Pixel(image, 5, 0), (css::Color{255, 255, 255, 255}));
}

// Scroll back and the normal content returns while the fixed content stays.
TEST(RasterizerTest, FixedRangeStaysPinnedAcrossScrollOffsets)
{
  DisplayList list;
  list.PushFixed();
  list.FillRect(0, 0, 10, 20, css::Color{0, 0, 255, 255});
  list.PopFixed();

  Rasterizer image(10, 50);
  for (int scroll : {0, 30, 45}) {
    image.Clear(css::Color{255, 255, 255, 255});
    image.SetScrollOffset(static_cast<float>(scroll));
    image.Rasterize(list);
    EXPECT_EQ(Pixel(image, 5, 5), (css::Color{0, 0, 255, 255})) << "scroll " << scroll;
    EXPECT_EQ(Pixel(image, 5, 30), (css::Color{255, 255, 255, 255})) << "scroll " << scroll;
  }
}

// Nested: a group inside a fixed range rasterizes with the pinning intact.
TEST(RasterizerTest, GroupInsideFixedRangeStaysPinned)
{
  DisplayList list;
  list.PushFixed();
  list.PushGroup(0.5f);
  list.FillRect(0, 0, 10, 10, css::Color{0, 0, 0, 255});
  list.PopGroup();
  list.PopFixed();

  Rasterizer image(10, 30);
  image.Clear(css::Color{255, 255, 255, 255});
  image.SetScrollOffset(10);
  image.Rasterize(list);
  // 50% black over white at the pinned position: ~127 gray.
  EXPECT_NEAR(static_cast<float>(Pixel(image, 5, 5).r), 127.0f, 2.0f);
}

TEST(RasterizerTest, BorderRect)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.BorderRect(2, 2, 10, 10, 2, 2, 2, 2, css::Color{0, 0, 0, 255});
  image.Rasterize(list);

  EXPECT_EQ(Pixel(image, 3, 3), (css::Color{0, 0, 0, 255}));       // top border
  EXPECT_EQ(Pixel(image, 5, 5), (css::Color{255, 255, 255, 255})); // inside
  EXPECT_EQ(Pixel(image, 3, 11), (css::Color{0, 0, 0, 255}));      // bottom border
}

TEST(RasterizerTest, TextRendering)
{
  Rasterizer image(64, 32);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.DrawText(0, 0, "A", 16, css::Color{0, 0, 0, 255});
  image.Rasterize(list);

  // The glyph 'A' has pixels; verify some are set within its 16x16 box.
  int dark_pixels = 0;
  for (int y = 0; y < 16; ++y) {
    for (int x = 0; x < 16; ++x) {
      const css::Color p = Pixel(image, x, y);
      if (p.r < 128) {
        ++dark_pixels;
      }
    }
  }
  EXPECT_GT(dark_pixels, 10);
}

TEST(RasterizerTest, GlyphsAreNotMirrored)
{
  Rasterizer image(16, 16);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.DrawText(0, 0, "/", 8, css::Color{0, 0, 0, 255});
  image.Rasterize(list);

  const auto dark = [&](int x, int y) { return Pixel(image, x, y).r < 128; };

  // '/' slopes from top-right down to bottom-left. A horizontally mirrored
  // glyph would instead put the top on the left and the bottom on the right.
  EXPECT_TRUE(dark(6, 0));  // top of the stroke sits on the right
  EXPECT_TRUE(dark(0, 6));  // bottom of the stroke sits on the left
  EXPECT_FALSE(dark(0, 0)); // top-left corner stays clear
  EXPECT_FALSE(dark(6, 6)); // bottom-right corner stays clear
}

TEST(RasterizerTest, TextMetrics)
{
  EXPECT_FLOAT_EQ(Rasterizer::CharWidth(16), 16.0f);
  EXPECT_FLOAT_EQ(Rasterizer::TextWidth("hello", 16), 80.0f);
}

TEST(RasterizerTest, DrawImageFractionalOriginAndUpscale)
{
  // Regression: a fractional destination origin plus an upscaled image used to
  // sample rgba at index -1 (floor of dst_y was below dst_y, so the first row
  // mapped to a negative source row) and crash in DrawImage.
  image::Image img;
  img.width = 10;
  img.height = 40; // taller than the 10px box -> upscale (ih > dst_h)
  img.rgba.assign(10u * 40u * 4u, 255);
  for (std::size_t i = 0; i < img.rgba.size(); i += 4) {
    img.rgba[i] = 255;     // R
    img.rgba[i + 1] = 0;   // G
    img.rgba[i + 2] = 0;   // B
    img.rgba[i + 3] = 255; // A
  }

  Rasterizer raster(64, 64);
  raster.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.DrawImage(0.0f, 10.4f, 20.0f, 10.0f, img, style::ObjectFit::kFill);
  raster.Rasterize(list);

  // A pixel inside the drawn box is red (the command ran without crashing).
  EXPECT_EQ(Pixel(raster, 10, 15).r, 255);
  EXPECT_EQ(Pixel(raster, 10, 15).g, 0);
}

TEST(RasterizerTest, FreeTypeTextRendering)
{
  if (graphics::FindSystemFonts(graphics::GenericFamily::kSansSerif).empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  graphics::FontRegistry registry;

  Rasterizer image(64, 32);
  image.Clear(css::Color{255, 255, 255, 255});
  image.SetFontRegistry(&registry);
  DisplayList list;
  list.DrawText(0, 0, "A", 16, css::Color{0, 0, 0, 255});
  image.Rasterize(list);

  // FreeType output is antialiased: some pixels must be strictly between the
  // background (255) and the text color (0), which the 8x8 fallback never
  // produces.  Also require actual dark pixels.
  bool saw_gray = false;
  int dark_pixels = 0;
  for (int y = 0; y < 32; ++y) {
    for (int x = 0; x < 64; ++x) {
      const uint8_t r = Pixel(image, x, y).r;
      if (r > 0 && r < 255) {
        saw_gray = true;
      }
      if (r < 128) {
        ++dark_pixels;
      }
    }
  }
  EXPECT_TRUE(saw_gray);
  EXPECT_GT(dark_pixels, 5);
}

TEST(RasterizerTest, BandBufferWithScrollMatchesFullBufferRows)
{
  // The banded screenshot path uses a band-height buffer plus SetVisibleBand /
  // SetScrollOffset instead of one full-page buffer.  Verify the mechanics at
  // the Rasterizer level first: each band must reproduce the corresponding
  // rows of a full-size render, including partial bands.
  DisplayList list;
  list.FillRect(0, 0, 32, 40, css::Color{255, 255, 255, 255}); // page background
  list.FillRect(4, 4, 10, 10, css::Color{255, 0, 0, 255});     // red box
  list.FillRect(4, 20, 10, 10, css::Color{0, 255, 0, 255});    // green box

  Rasterizer full(32, 40);
  full.Clear(css::Color{255, 255, 255, 255});
  full.Rasterize(list);

  const int band_heights[] = {16, 16, 8}; // 40 rows total
  Rasterizer band(32, 16);
  int y0 = 0;
  for (const int rows : band_heights) {
    band.ClearBand(0, rows, css::Color{255, 255, 255, 255});
    band.SetVisibleBand(0, rows);
    band.SetScrollOffset(static_cast<float>(y0));
    band.Rasterize(list);
    band.ResetVisibleBand();
    for (int y = 0; y < rows; ++y) {
      for (int x = 0; x < 32; ++x) {
        ASSERT_EQ(Pixel(band, x, y), Pixel(full, x, y0 + y))
            << "band y0=" << y0 << " pixel (" << x << ", " << y0 + y << ")";
      }
    }
    y0 += rows;
  }
}

TEST(RasterizerTest, WritePpm)
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "neko_paint_test";
  fs::create_directories(dir);
  const fs::path file = dir / "out.ppm";

  Rasterizer image(4, 3);
  image.Clear(css::Color{10, 20, 30, 255});
  const auto result = WritePpm(file.string(), image);
  ASSERT_TRUE(result.has_value());

  std::ifstream in(file, std::ios::binary);
  ASSERT_TRUE(in.is_open());
  // rdbuf(), not istreambuf_iterator: GCC 13 reports a false-positive
  // -Wnull-dereference in libstdc++ under -O2 + -Werror (CI tsan job).
  std::ostringstream buffer;
  buffer << in.rdbuf();
  std::string content = buffer.str();
  in.close();
  EXPECT_EQ(content.substr(0, 11), "P6\n4 3\n255\n");
  // 11-byte header + 4*3*3 bytes of RGB data.
  EXPECT_EQ(content.size(), 11u + 36u);

  fs::remove_all(dir);
}

TEST(PainterTest, DisplayListFromPage)
{
  auto doc = html::Parser("<body><div style=\"background-color: #00ff00\">"
                          "<p style=\"color: #0000ff\">Hello</p></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 800);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  ASSERT_FALSE(list.commands().empty());

  bool found_fill = false;
  bool found_text = false;
  for (const DrawCommand& command : list.commands()) {
    if (command.type == CommandType::kFillRect && command.color == css::Color{0, 255, 0, 255}) {
      found_fill = true;
    }
    if (command.type == CommandType::kDrawText && command.text == "Hello") {
      found_text = true;
      EXPECT_EQ(command.text_color, (css::Color{0, 0, 255, 255}));
    }
  }
  EXPECT_TRUE(found_fill);
  EXPECT_TRUE(found_text);
}

// opacity (CSS Color 4 §3.2): the element's subtree paints inside a
// PushGroup/PopGroup pair carrying the clamped alpha; siblings outside the
// element are not grouped.  (Positioned descendants currently escape the
// group -- see the matrix; they are painted by Paint()'s global pass.)
TEST(PainterTest, OpacityWrapsSubtreeInGroup)
{
  auto doc = html::Parser("<div style=\"opacity: 0.5\">"
                          "<p style=\"background-color:#00ff00\">x</p></div>"
                          "<p style=\"background-color:#ff0000\">y</p>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 800);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();

  int group_depth = 0;
  int pushes = 0;
  bool green_in_group = false;
  bool red_in_group = false;
  for (const DrawCommand& command : list.commands()) {
    if (command.type == CommandType::kPushGroup) {
      ++group_depth;
      ++pushes;
      EXPECT_FLOAT_EQ(command.alpha, 0.5f);
    } else if (command.type == CommandType::kPopGroup) {
      --group_depth;
    } else if (command.type == CommandType::kFillRect &&
               command.color == (css::Color{0, 255, 0, 255})) {
      green_in_group = group_depth > 0;
    } else if (command.type == CommandType::kFillRect &&
               command.color == (css::Color{255, 0, 0, 255})) {
      red_in_group = group_depth > 0;
    }
  }
  EXPECT_EQ(pushes, 1);
  EXPECT_EQ(group_depth, 0); // balanced
  EXPECT_TRUE(green_in_group);
  EXPECT_FALSE(red_in_group);
}

// ---------------------------------------------------------------------------
// Native widget innards (WHATWG §15.5 "Wave 2").
// ---------------------------------------------------------------------------

namespace {

// Counts FillRect commands of a specific ink color: the widget marks are the
// only black/gray 1px-row fills a control emits (chrome uses BorderRect and
// a white background fill).
int CountInkRuns(const std::string& html, css::Color ink)
{
  auto doc = html::Parser(html).Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);
  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  int runs = 0;
  for (const DrawCommand& command : list.commands()) {
    if (command.type == CommandType::kFillRect && command.color == ink) {
      ++runs;
    }
  }
  return runs;
}

} // namespace

// A checked checkbox paints its tick (6 ink runs of the 9x9 tick bitmap);
// an unchecked one paints none.
TEST(PainterTest, CheckboxCheckedPaintsTick)
{
  const css::Color black{0, 0, 0, 255};
  EXPECT_EQ(CountInkRuns("<body><input type=\"checkbox\" checked></body>", black), 6);
  EXPECT_EQ(CountInkRuns("<body><input type=\"checkbox\"></body>", black), 0);
}

// A checked radio paints its dot (7 rows); an unchecked one paints none.
TEST(PainterTest, RadioCheckedPaintsDot)
{
  const css::Color black{0, 0, 0, 255};
  EXPECT_EQ(CountInkRuns("<body><input type=\"radio\" checked></body>", black), 7);
  EXPECT_EQ(CountInkRuns("<body><input type=\"radio\"></body>", black), 0);
}

// <select> always paints its drop-down arrow (4 rows).
TEST(PainterTest, SelectPaintsDropArrow)
{
  const css::Color black{0, 0, 0, 255};
  EXPECT_EQ(CountInkRuns("<body><select></select></body>", black), 4);
  EXPECT_EQ(CountInkRuns("<body></body>", black), 0);
}

namespace {

const layout::LayoutBox* FindBoxByTag(const layout::LayoutBox& box, std::string_view tag)
{
  if (box.element != nullptr && box.element->tag_name() == tag) {
    return &box;
  }
  for (const auto& child : box.children) {
    if (const layout::LayoutBox* found = FindBoxByTag(*child, tag)) {
      return found;
    }
  }
  return nullptr;
}

} // namespace

// A <summary> disclosure control paints its triangle in the reserved gutter:
// 7 one-pixel rows when collapsed (right-pointing) and 4 when open
// (down-pointing).
TEST(PainterTest, DetailsSummaryPaintsDisclosureTriangle)
{
  const css::Color black{0, 0, 0, 255};
  EXPECT_EQ(CountInkRuns("<body><details><summary>Title</summary></details></body>", black), 7);
  EXPECT_EQ(CountInkRuns("<body><details open><summary>Title</summary></details></body>", black),
            4);
  EXPECT_EQ(CountInkRuns("<body><details><summary>T</summary></details></body>", black), 7);
}

// Pixel-level companion: the triangle ink actually lands left of the summary's
// content (in the gutter), not on the text.
TEST(PainterTest, DetailsMarkerPixelsSitInTheGutter)
{
  auto doc = html::Parser("<body><details><summary>Title</summary></details></body>").Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);
  ASSERT_NE(root, nullptr);
  const layout::LayoutBox* summary = FindBoxByTag(*root, "summary");
  ASSERT_NE(summary, nullptr);
  ASSERT_TRUE(summary->details_summary);

  Rasterizer image(400, 80);
  image.Clear(css::Color{255, 255, 255, 255});
  Painter painter(root.get());
  image.Rasterize(painter.Paint());

  bool marker_ink = false;
  for (int y = 0; y < 80; ++y) {
    for (int x = 0; x < 400; ++x) {
      if (static_cast<float>(x) >= summary->content_x()) {
        continue;
      }
      if (Pixel(image, x, y) == (css::Color{0, 0, 0, 255})) {
        marker_ink = true;
      }
    }
  }
  EXPECT_TRUE(marker_ink);
}

// The disabled control draws its marks in gray (faded ink), not black.
TEST(PainterTest, DisabledWidgetDrawsGrayInk)
{
  EXPECT_EQ(CountInkRuns("<body><input type=\"checkbox\" checked disabled></body>",
                         css::Color{0x80, 0x80, 0x80, 255}),
            6);
  EXPECT_EQ(CountInkRuns("<body><input type=\"checkbox\" checked disabled></body>",
                         css::Color{0, 0, 0, 255}),
            0);
}

// End-to-end: the tick lands on the exact bitmap pixels in the raster.  A
// display:block control sits at an integer origin (an inline-block is
// baseline-aligned at a fractional y, which the integer-span rasterizer
// would dilate).
TEST(PainterTest, TickPixelsLandExactly)
{
  auto doc = html::Parser("<body style=\"margin:0\">"
                          "<input type=\"checkbox\" checked style=\"display:block\"></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 100);
  Painter painter(root.get());
  Rasterizer image(100, 100);
  image.Clear(css::Color{255, 255, 255, 255});
  image.Rasterize(painter.Paint());

  const auto dark = [&image](int x, int y) {
    const std::size_t p = (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width()) +
                           static_cast<std::size_t>(x)) *
                          4;
    return image.pixels()[p] < 128;
  };
  // The 13x13 widget is at (0,0) with a 2px border: content at (2,2), the
  // 9x9 tick bitmap one row/column each -> the top-right tick pixels of
  // bitmap row 1 (cols 6-8) land at x=8..10, y=3.
  EXPECT_TRUE(dark(8, 3));
  EXPECT_TRUE(dark(10, 3));
  EXPECT_FALSE(dark(11, 3)); // outside the bitmap (and the content box)
  EXPECT_FALSE(dark(5, 3));  // bitmap row 1 is empty at col 3
  // The bottom vertex (bitmap row 5, cols 3-4) is lit; row 6 is empty.
  EXPECT_TRUE(dark(5, 7));
  EXPECT_FALSE(dark(5, 8));
}

// ---------------------------------------------------------------------------
// Stacking contexts (CSS 2.1 §9.9 / simplified Appendix E).
// ---------------------------------------------------------------------------

// An opacity element's positioned descendants paint INSIDE its group (they
// belong to the stacking context it establishes): a .5 box containing an
// absolute child fades the child too.
TEST(PainterTest, PositionedExceptionDescendantsJoinTheOpacityGroup)
{
  auto doc = html::Parser("<body style=\"margin:0;background:#ffffff\">"
                          "<div style=\"opacity:0.5;position:relative;width:100px;height:100px;"
                          "background:#c04040\">"
                          "<div style=\"position:absolute;left:10px;top:10px;width:50px;"
                          "height:50px;background:#4040c0\"></div></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 200);
  Painter painter(root.get());
  Rasterizer image(200, 200);
  image.Clear(css::Color{255, 255, 255, 255});
  image.Rasterize(painter.Paint());

  // The absolute child (opaque blue) sits inside the .5 group: faded blue
  // over white.  Group alpha is quantised to 128/255 by the integer
  // fixed-point blending, so the exact result is (159, 159, 223) — notably
  // NOT (64, 64, 192), which is what painting the child outside the group
  // at full opacity would produce.
  const css::Color inside = Pixel(image, 30, 30);
  EXPECT_EQ(inside, (css::Color{159, 159, 223, 255}));
}

// z-index sorts within the nearest stacking context, not globally: a
// z-index:100 box nested under a z-index:5 context root stays BELOW the
// root context's z-index:10 sibling.
TEST(PainterTest, ZIndexSortsWithinItsStackingContext)
{
  auto doc = html::Parser("<body style=\"margin:0\">"
                          "<div style=\"position:absolute;z-index:5;left:0;top:0;width:100px;"
                          "height:100px;background:#ff0000\">"
                          "<div style=\"position:absolute;z-index:100;left:0;top:0;width:100px;"
                          "height:100px;background:#00ff00\"></div></div>"
                          "<div style=\"position:absolute;z-index:10;left:50px;top:50px;"
                          "width:100px;height:100px;background:#0000ff\"></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 200);
  Painter painter(root.get());
  Rasterizer image(200, 200);
  image.Clear(css::Color{255, 255, 255, 255});
  image.Rasterize(painter.Paint());

  // All three overlap at (60,60): the z:10 context paints last.
  EXPECT_EQ(Pixel(image, 60, 60), (css::Color{0, 0, 255, 255}));
  // The green child covers its own context root's red outside the overlap.
  EXPECT_EQ(Pixel(image, 20, 20), (css::Color{0, 255, 0, 255}));
}

// A z-index:auto positioned box establishes no stacking context: its
// positioned descendants roll up into the enclosing context's tiers and
// sort there by their own z-index (a deep dropdown above a z:10 sibling).
TEST(PainterTest, ZIndexAutoDescendantsRollUpToTheEnclosingContext)
{
  auto doc = html::Parser("<body style=\"margin:0\">"
                          "<div style=\"position:absolute;left:0;top:0;width:100px;"
                          "height:100px;background:#ff0000\">"
                          "<div style=\"position:absolute;z-index:100;left:0;top:0;width:100px;"
                          "height:100px;background:#00ff00\"></div></div>"
                          "<div style=\"position:absolute;z-index:10;left:50px;top:50px;"
                          "width:100px;height:100px;background:#0000ff\"></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 200);
  Painter painter(root.get());
  Rasterizer image(200, 200);
  image.Clear(css::Color{255, 255, 255, 255});
  image.Rasterize(painter.Paint());

  // Green (z:100, rolled up to the root context) paints above the z:10 blue.
  EXPECT_EQ(Pixel(image, 60, 60), (css::Color{0, 255, 0, 255}));
}

// Negative z-index paints BELOW the in-flow content of its context
// (Appendix E step 2 before steps 3-5).
TEST(PainterTest, NegativeZIndexPaintsBelowInFlowContent)
{
  auto doc = html::Parser("<body style=\"margin:0\">"
                          "<div style=\"position:absolute;z-index:-1;left:0;top:0;width:100px;"
                          "height:100px;background:#ff0000\"></div>"
                          "<div style=\"width:100px;height:100px;background:#00ff00\"></div>"
                          "</body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 200);
  Painter painter(root.get());
  Rasterizer image(200, 200);
  image.Clear(css::Color{255, 255, 255, 255});
  image.Rasterize(painter.Paint());

  // The green in-flow block covers the negative z-index red.
  EXPECT_EQ(Pixel(image, 50, 50), (css::Color{0, 255, 0, 255}));
}

TEST(PainterTest, EndToEndRasterization)
{
  auto doc = html::Parser("<body style=\"background-color: #ffffff\">"
                          "<div style=\"background-color: #ff0000; width: 100px; height: 40px\">"
                          "hi</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  Rasterizer image(400, 200);
  image.Clear(css::Color{255, 255, 255, 255});
  image.Rasterize(list);

  // The red div starts at body content (8,8) and is 100x40.
  const css::Color red = Pixel(image, 50, 20);
  EXPECT_EQ(red, (css::Color{255, 0, 0, 255}));
}

TEST(PainterTest, InlineBlockPaintsInnerBlockBackground)
{
  // An inline-block's inner block layout (background) must be painted even
  // though it lives inside a line box, not a block child.
  auto doc = html::Parser("<body><div><span style=\"display:inline-block;background-color:#ff0000;"
                          "width:100px;height:40px\">x</span></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  ASSERT_FALSE(list.commands().empty());

  bool found = false;
  for (const DrawCommand& c : list.commands()) {
    if (c.type == CommandType::kFillRect && c.color == css::Color{255, 0, 0, 255}) {
      EXPECT_FLOAT_EQ(c.width, 100.0f);
      EXPECT_FLOAT_EQ(c.height, 40.0f);
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST(PainterTest, VisibilityHiddenKeepsLayoutButSkipsPainting)
{
  // CSS 2.2 §11.2: a hidden box keeps its layout space but paints nothing;
  // a descendant that sets visibility:visible paints again.  Real pages hide
  // ad slots and un-hydrated card wrappers this way.
  auto doc = html::Parser(
                 "<body><div style=\"visibility:hidden;background-color:#ff0000;width:100px;"
                 "height:40px\"><span style=\"background-color:#00ff00;width:10px;height:10px;"
                 "display:inline-block\">hidden</span>"
                 "<span style=\"visibility:visible;background-color:#0000ff;width:10px;height:10px;"
                 "display:inline-block\">shown</span></div>"
                 "<p>after</p></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);

  // The hidden div still occupies its 40px of layout.
  const dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  bool has_red = false;
  bool has_green = false;
  bool has_blue = false;
  bool has_hidden_text = false;
  bool has_shown_text = false;
  for (const DrawCommand& c : list.commands()) {
    if (c.type == CommandType::kFillRect && c.color == css::Color{255, 0, 0, 255}) {
      has_red = true;
    }
    if (c.type == CommandType::kFillRect && c.color == css::Color{0, 255, 0, 255}) {
      has_green = true;
    }
    if (c.type == CommandType::kFillRect && c.color == css::Color{0, 0, 255, 255}) {
      has_blue = true;
    }
    if (c.type == CommandType::kDrawText && c.text == "hidden") {
      has_hidden_text = true;
    }
    if (c.type == CommandType::kDrawText && c.text == "shown") {
      has_shown_text = true;
    }
  }
  EXPECT_FALSE(has_red) << "hidden background must not paint";
  EXPECT_FALSE(has_green) << "hidden child must not paint";
  EXPECT_FALSE(has_hidden_text) << "hidden text must not paint";
  EXPECT_TRUE(has_blue) << "a visibility:visible child paints again";
  EXPECT_TRUE(has_shown_text) << "text of a visibility:visible child paints";
}

// Consecutive text runs with the same draw state are painted as one command
// (fewer rasterizer calls per line), but an atomic inline box between them
// must break the chain: the merged text would be drawn past the box.
TEST(PainterTest, AdjacentRunsMergeButNotAcrossAnInlineBox)
{
  auto doc = html::Parser("<body style=\"margin:0\"><div style=\"width:300px\">"
                          "alpha beta gamma"
                          "<span style=\"display:inline-block;width:40px;height:10px\"></span>"
                          "delta epsilon</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 300);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  std::vector<std::string> texts;
  for (const DrawCommand& command : list.commands()) {
    if (command.type == CommandType::kDrawText) {
      texts.push_back(command.text);
    }
  }
  // The words before the inline-block merge into one command, the ones after
  // into another; neither side may contain the other side's text.
  ASSERT_EQ(texts.size(), 2u);
  EXPECT_EQ(texts[0], "alpha beta gamma");
  EXPECT_EQ(texts[1], "delta epsilon");
}

TEST(PainterTest, InlineElementBackgroundAndPaddingArePainted)
{
  // A padded inline element with a background paints a filled rect behind its
  // text (CSS 2.2 §8.4.1) — e.g. a padded overlay link on a photo.  The rect
  // includes the horizontal/vertical padding, so it extends past the glyphs.
  auto doc = html::Parser("<body style=\"margin:0\"><div>"
                          "<span style=\"background-color:#222222;padding:6px 15px;"
                          "color:#fff\">LINK</span></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();

  bool found = false;
  for (const DrawCommand& c : list.commands()) {
    if (c.type == CommandType::kFillRect && c.color == css::Color{0x22, 0x22, 0x22, 255}) {
      // 15px left padding extends left of the text content, so the padded rect
      // starts left of the first glyph and is wider than the run.
      EXPECT_LT(c.x, 0.0f);
      EXPECT_GT(c.width, 30.0f);
      EXPECT_GT(c.height, 10.0f);
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST(PainterTest, PositionedPaintsAboveInFlowContent)
{
  // CSS 2.1 Appendix E: absolutely-positioned boxes paint after in-flow
  // content of the same stacking context.  Painting them inside their own box
  // let a later in-flow sibling cover them — a dropdown menu was hidden
  // behind the page content below the header.
  auto doc = html::Parser("<body style=\"margin:0\">"
                          "<div style=\"position:absolute;width:50px;height:50px;"
                          "background:#0000ff\"></div>"
                          "<div style=\"height:100px;background:#ff0000\"></div>"
                          "</body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  int blue = -1;
  int red = -1;
  for (std::size_t i = 0; i < list.commands().size(); ++i) {
    const DrawCommand& c = list.commands()[i];
    if (c.type != CommandType::kFillRect) {
      continue;
    }
    if (c.color == css::Color{0, 0, 255, 255}) {
      blue = static_cast<int>(i);
    } else if (c.color == css::Color{255, 0, 0, 255}) {
      red = static_cast<int>(i);
    }
  }
  ASSERT_GE(blue, 0);
  ASSERT_GE(red, 0);
  EXPECT_GT(blue, red) << "the positioned box must paint after in-flow content";
}

TEST(PainterTest, ZIndexOrdersPositionedElements)
{
  // z-index (CSS 2.1 §9.9): a higher value paints above a lower one.
  auto doc = html::Parser("<body style=\"margin:0\">"
                          "<div style=\"position:absolute;z-index:5;width:50px;"
                          "height:50px;background:#0000ff\"></div>"
                          "<div style=\"position:absolute;z-index:1;width:50px;"
                          "height:50px;background:#00ff00\"></div>"
                          "</body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();
  int z5 = -1;
  int z1 = -1;
  for (std::size_t i = 0; i < list.commands().size(); ++i) {
    const DrawCommand& c = list.commands()[i];
    if (c.type != CommandType::kFillRect) {
      continue;
    }
    if (c.color == css::Color{0, 0, 255, 255}) {
      z5 = static_cast<int>(i);
    } else if (c.color == css::Color{0, 255, 0, 255}) {
      z1 = static_cast<int>(i);
    }
  }
  ASSERT_GE(z5, 0);
  ASSERT_GE(z1, 0);
  EXPECT_GT(z5, z1) << "z-index:5 must paint after z-index:1";
}

// ---------------------------------------------------------------------------
// Renderer performance: buffer reuse, scroll blit, bands, parallel raster.
// ---------------------------------------------------------------------------

TEST(RasterizerTest, ResizeReusesBufferStorage)
{
  Rasterizer image(100, 100);
  image.Clear(css::Color{1, 2, 3, 255});
  const uint8_t* before = image.pixels().data();
  // Shrink then grow within the previous capacity: the storage (and its data
  // pointer) must be reused, so per-frame paints do not reallocate.
  image.Resize(80, 60);
  EXPECT_EQ(image.pixels().data(), before);
  image.Resize(100, 100);
  EXPECT_EQ(image.pixels().data(), before);
  // Content that never left the buffer (inside the shrunk 80x60 region) is
  // preserved across the resize cycle.
  EXPECT_EQ(Pixel(image, 40, 40), (css::Color{1, 2, 3, 255}));
}

TEST(RasterizerTest, ShiftRowsScrollsBufferContent)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  // A red block in the top half, blue in the bottom half.
  list.FillRect(0, 0, 20, 8, css::Color{255, 0, 0, 255});
  list.FillRect(0, 12, 20, 8, css::Color{0, 0, 255, 255});
  image.Rasterize(list);

  image.ShiftRows(5); // content moves down by 5 rows
  // The exposed top band is stale by design; the caller re-rasterizes it.
  image.ClearBand(0, 5, css::Color{255, 255, 255, 255});
  EXPECT_EQ(Pixel(image, 10, 3), (css::Color{255, 255, 255, 255})); // top cleared
  EXPECT_EQ(Pixel(image, 10, 6), (css::Color{255, 0, 0, 255}));     // red moved down
  EXPECT_EQ(Pixel(image, 10, 17), (css::Color{0, 0, 255, 255}));    // blue moved down

  Rasterizer image2(20, 20);
  image2.Clear(css::Color{255, 255, 255, 255});
  DisplayList list2;
  list2.FillRect(0, 0, 20, 8, css::Color{255, 0, 0, 255});
  image2.Rasterize(list2);
  image2.ShiftRows(-3); // content moves up by 3 rows
  image2.ClearBand(17, 20, css::Color{255, 255, 255, 255});
  EXPECT_EQ(Pixel(image2, 10, 1), (css::Color{255, 0, 0, 255})); // red moved up
  EXPECT_EQ(Pixel(image2, 10, 10), (css::Color{255, 255, 255, 255}));
}

TEST(RasterizerTest, VisibleBandRestrictsDrawing)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.FillRect(0, 0, 20, 20, css::Color{255, 0, 0, 255});
  image.SetVisibleBand(5, 10);
  image.Rasterize(list);
  image.ResetVisibleBand();

  EXPECT_EQ(Pixel(image, 10, 5), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Pixel(image, 10, 9), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Pixel(image, 10, 4), (css::Color{255, 255, 255, 255}));  // outside band
  EXPECT_EQ(Pixel(image, 10, 10), (css::Color{255, 255, 255, 255})); // outside band
}

TEST(RasterizerTest, ClearBandOnlyTouchesBand)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 0, 0, 255});
  image.ClearBand(5, 10, css::Color{255, 255, 255, 255});
  EXPECT_EQ(Pixel(image, 10, 7), (css::Color{255, 255, 255, 255}));
  EXPECT_EQ(Pixel(image, 10, 3), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Pixel(image, 10, 12), (css::Color{255, 0, 0, 255}));
}

TEST(RasterizerTest, ParallelRasterizationMatchesSerial)
{
  // A display list exercising rects, clips, the embedded-font text fallback
  // and an image; the parallel banded path must produce byte-identical output.
  DisplayList list;
  list.FillRect(0, 0, 64, 64, css::Color{240, 240, 240, 255});
  list.PushClip(4, 4, 56, 56);
  list.FillRect(0, 0, 64, 64, css::Color{255, 0, 0, 255});
  list.PopClip();
  list.FillRoundRect(8, 8, 20, 20, 4.0f, css::Color{0, 255, 0, 255});
  list.DrawText(4, 10, "Hello", 16, css::Color{0, 0, 255, 255});
  image::Image img;
  img.width = 8;
  img.height = 8;
  img.rgba.assign(8u * 8u * 4u, 255);
  for (std::size_t i = 0; i < img.rgba.size(); i += 4) {
    img.rgba[i] = 200;
    img.rgba[i + 3] = 255;
  }
  list.DrawImage(30, 30, 24, 24, img, style::ObjectFit::kFill);

  base::ThreadPool pool(4);
  Rasterizer serial(64, 64);
  serial.Clear(css::Color{255, 255, 255, 255});
  serial.Rasterize(list);

  Rasterizer parallel(64, 64);
  parallel.Clear(css::Color{255, 255, 255, 255});
  parallel.RasterizeParallel(list, pool, /*min_band_height=*/4);

  ASSERT_EQ(serial.pixels().size(), parallel.pixels().size());
  EXPECT_EQ(serial.pixels(), parallel.pixels());
}

TEST(RasterizerTest, ParallelRasterizationRespectsVisibleBand)
{
  // A caller-set visible band (banded screenshot, scroll blit) must be
  // intersected into every worker band: rows outside the band keep the
  // pre-existing buffer content in the parallel path too, exactly like the
  // serial path leaves them untouched.
  DisplayList list;
  list.FillRect(0, 0, 32, 32, css::Color{255, 0, 0, 255});

  base::ThreadPool pool(4);
  Rasterizer serial(32, 32);
  serial.Clear(css::Color{0, 0, 255, 255}); // sentinel outside the band
  serial.SetVisibleBand(8, 16);
  serial.Rasterize(list);
  serial.ResetVisibleBand();

  Rasterizer parallel(32, 32);
  parallel.Clear(css::Color{0, 0, 255, 255});
  parallel.SetVisibleBand(8, 16);
  parallel.RasterizeParallel(list, pool, /*min_band_height=*/4);
  parallel.ResetVisibleBand();

  EXPECT_EQ(serial.pixels(), parallel.pixels());
  EXPECT_EQ(Pixel(parallel, 16, 7), (css::Color{0, 0, 255, 255}));  // above the band
  EXPECT_EQ(Pixel(parallel, 16, 16), (css::Color{0, 0, 255, 255})); // below the band
  EXPECT_EQ(Pixel(parallel, 16, 12), (css::Color{255, 0, 0, 255})); // inside the band
}

TEST(RasterizerTest, IntegerBlendMatchesReferenceAlpha)
{
  // A semi-transparent red over an opaque blue: the integer fixed-point blend
  // must equal the reference float computation up to one LSB.
  const css::Color src{255, 0, 0, 128};
  const css::Color dst{0, 0, 255, 255};
  const float sa = static_cast<float>(src.a) / 255.0f;
  const float da = static_cast<float>(dst.a) / 255.0f;
  const float out_a = sa + da * (1.0f - sa);
  const auto ref = [&](uint8_t s, uint8_t d) -> uint8_t {
    return static_cast<uint8_t>(
        (static_cast<float>(s) * sa + static_cast<float>(d) * da * (1.0f - sa)) / out_a + 0.5f);
  };

  Rasterizer image(1, 1);
  image.Clear(dst);
  DisplayList list;
  list.FillRect(0, 0, 1, 1, src);
  image.Rasterize(list);

  const css::Color out = Pixel(image, 0, 0);
  const uint8_t ref_r = ref(src.r, dst.r);
  const uint8_t ref_b = ref(src.b, dst.b);
  // Integer math rounds slightly differently; allow one LSB of difference.
  EXPECT_LE(std::abs(static_cast<int>(out.r) - static_cast<int>(ref_r)), 1);
  EXPECT_LE(std::abs(static_cast<int>(out.b) - static_cast<int>(ref_b)), 1);
  EXPECT_LE(std::abs(static_cast<int>(out.a) -
                     static_cast<int>(static_cast<uint8_t>(out_a * 255.0f + 0.5f))),
            1);
}

TEST(SvgTextShaperTest, RendersRealGlyphsThroughTheFontRegistry)
{
  if (graphics::FindSystemFonts(graphics::GenericFamily::kSansSerif).empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  graphics::FontRegistry fonts;
  const image::SvgTextShaper shaper = CreateSvgTextShaper(fonts);
  const std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"80\" height=\"40\">"
                          "<text x=\"4\" y=\"30\" font-size=\"24\" fill=\"#000000\">H</text>"
                          "</svg>";
  const auto decoded = image::DecodeSvg(svg, shaper);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message();
  const image::Image& img = decoded.value();
  ASSERT_EQ(img.width, 80);
  ASSERT_EQ(img.height, 40);
  int dark_pixels = 0;
  int left_edge_dark = 0;
  for (int y = 0; y < img.height; ++y) {
    for (int x = 0; x < img.width; ++x) {
      const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(img.width) +
                               static_cast<std::size_t>(x)) *
                              4;
      if (img.rgba[idx + 3] > 128 && img.rgba[idx] < 64) {
        ++dark_pixels;
        if (x < 3) {
          ++left_edge_dark;
        }
      }
    }
  }
  // Different system sans-serif faces vary in stroke weight, so assert on a
  // meaningful filled area rather than a single hard-coded pixel count.  The
  // glyph still needs to occupy a visible portion of the canvas and remain
  // above the baseline box (SVG coordinates are not flipped here).
  const int minimum_dark_pixels = static_cast<int>(img.width * img.height * 0.015);
  EXPECT_GT(dark_pixels, minimum_dark_pixels);
  EXPECT_EQ(left_edge_dark, 0);
  const std::size_t above =
      (static_cast<std::size_t>(2) * static_cast<std::size_t>(img.width) + 40) * 4;
  EXPECT_EQ(img.rgba[above + 3], 0);
}

TEST(SvgTextShaperTest, MeasuresTheSameAdvanceTheFontReports)
{
  if (graphics::FindSystemFonts(graphics::GenericFamily::kSansSerif).empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  graphics::FontRegistry fonts;
  const graphics::FontSelector* selector = fonts.SelectorFor("sans-serif");
  ASSERT_NE(selector, nullptr);
  const image::SvgTextShaper shaper = CreateSvgTextShaper(fonts);
  std::vector<image::SvgGlyphOutline> glyphs;
  ASSERT_TRUE(shaper("sans-serif", false, false, 20.0, "Hello", glyphs));
  ASSERT_EQ(glyphs.size(), 5u);
  double total = 0;
  for (const image::SvgGlyphOutline& glyph : glyphs) {
    total += glyph.advance;
  }
  EXPECT_NEAR(total, static_cast<double>(selector->TextWidth("Hello", 20.0f)), 0.6);
}

// ---------------------------------------------------------------------------
// CSS linear-gradient backgrounds.
// ---------------------------------------------------------------------------

namespace {

std::vector<style::LinearGradientStop> TwoStopGradient(const css::Color& start,
                                                       const css::Color& end)
{
  return {style::LinearGradientStop{start, 0.0F}, style::LinearGradientStop{end, 1.0F}};
}

} // namespace

TEST(RasterizerTest, LinearGradientAxisAndAngle)
{
  const css::Color red{255, 0, 0, 255};
  const css::Color blue{0, 0, 255, 255};

  // Horizontal (`to right` = 90deg): red at the left, blue at the right.
  Rasterizer horizontal(100, 20);
  horizontal.Clear(css::Color{255, 255, 255, 255});
  DisplayList hlist;
  hlist.FillLinearGradient(0, 0, 100, 20, 0, 90.0F, TwoStopGradient(red, blue));
  horizontal.Rasterize(hlist);
  EXPECT_GT(Pixel(horizontal, 2, 10).r, 240);
  EXPECT_LT(Pixel(horizontal, 2, 10).b, 15);
  EXPECT_LT(Pixel(horizontal, 97, 10).r, 15);
  EXPECT_GT(Pixel(horizontal, 97, 10).b, 240);

  // Default `to bottom` = 180deg: red at the top, blue at the bottom.
  Rasterizer vertical(20, 100);
  vertical.Clear(css::Color{255, 255, 255, 255});
  DisplayList vlist;
  vlist.FillLinearGradient(0, 0, 20, 100, 0, 180.0F, TwoStopGradient(red, blue));
  vertical.Rasterize(vlist);
  EXPECT_GT(Pixel(vertical, 10, 2).r, 240);
  EXPECT_GT(Pixel(vertical, 10, 97).b, 240);

  // 135deg points down-right: top-left red, bottom-right blue.
  Rasterizer angled(20, 20);
  angled.Clear(css::Color{255, 255, 255, 255});
  DisplayList alist;
  alist.FillLinearGradient(0, 0, 20, 20, 0, 135.0F, TwoStopGradient(red, blue));
  angled.Rasterize(alist);
  EXPECT_GT(Pixel(angled, 1, 1).r, 220);
  EXPECT_GT(Pixel(angled, 18, 18).b, 220);
}

TEST(RasterizerTest, LinearGradientTransparentStopUsesPremultipliedAlpha)
{
  Rasterizer image(100, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  // Fully transparent blue -> opaque blue over white.  Interpolating the RGB
  // channels naively (without premultiplication) would darken the middle
  // toward black; premultiplied interpolation keeps the middle a white-blue
  // blend.
  list.FillLinearGradient(0,
                          0,
                          100,
                          20,
                          0,
                          90.0F,
                          TwoStopGradient(css::Color{0, 0, 255, 0}, css::Color{0, 0, 255, 255}));
  image.Rasterize(list);

  const css::Color middle = Pixel(image, 50, 10);
  EXPECT_GT(middle.r, 100); // white shows through
  EXPECT_LT(middle.r, 160);
  EXPECT_GT(middle.b, 240);
  // The last pixel is almost opaque: a 1/255 white contribution from
  // source-over blending is expected, not an exact opaque blue.
  const css::Color end = Pixel(image, 99, 10);
  EXPECT_GT(end.b, 250);
  EXPECT_LT(end.r, 10);
}

TEST(RasterizerTest, LinearGradientHonorsRoundedCorners)
{
  Rasterizer image(20, 20);
  image.Clear(css::Color{255, 255, 255, 255});
  DisplayList list;
  list.FillLinearGradient(0,
                          0,
                          20,
                          20,
                          8.0F,
                          90.0F,
                          TwoStopGradient(css::Color{255, 0, 0, 255}, css::Color{0, 0, 255, 255}));
  image.Rasterize(list);

  // The pixel centre at (0.5, 0.5) is outside the radius-8 quarter circle.
  EXPECT_EQ(Pixel(image, 0, 0), (css::Color{255, 255, 255, 255}));
  EXPECT_EQ(Pixel(image, 19, 19), (css::Color{255, 255, 255, 255}));
  // The middle is painted.
  const css::Color middle = Pixel(image, 10, 10);
  EXPECT_GT(middle.b, 100);
  EXPECT_GT(middle.r, 100);
}

TEST(PainterTest, GradientLayersPaintBottomToTopWithClips)
{
  // The baidu.com search-box trick: a white padding-box layer over a green
  // border-box layer, with a transparent border revealing the border gradient
  // and a border-radius rounding both.
  auto doc = html::Parser("<html><body style=\"margin:0;background:#ffffff\">"
                          "<div id=\"box\" style=\"width:200px;height:60px;"
                          "border:6px solid transparent;border-radius:12px;"
                          "box-sizing:border-box;"
                          "background: linear-gradient(white, white) padding-box,"
                          " linear-gradient(90deg, #00ff00, #00ff00) border-box\"></div>"
                          "<button id=\"submit\" style=\"display:block;width:120px;"
                          "height:40px;border:none;"
                          "background: linear-gradient(90deg, #0000ff, #0000ff)\">go</button>"
                          "</body></html>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 400);

  Painter painter(root.get());
  const DisplayList list = painter.Paint();

  std::vector<const DrawCommand*> gradients;
  for (const DrawCommand& command : list.commands()) {
    if (command.type == CommandType::kFillLinearGradient) {
      gradients.push_back(&command);
    }
  }
  ASSERT_EQ(gradients.size(), 3u); // green + white for the box, blue button

  // Bottom-most first: the border-box layer, then the white padding-box layer.
  EXPECT_EQ(gradients[0]->gradient_stops[0].color, (css::Color{0, 255, 0, 255}));
  EXPECT_FLOAT_EQ(gradients[0]->width, 200.0F);
  EXPECT_FLOAT_EQ(gradients[0]->height, 60.0F);
  EXPECT_FLOAT_EQ(gradients[0]->radius, 12.0F);
  EXPECT_FLOAT_EQ(gradients[1]->x, 6.0F);
  EXPECT_FLOAT_EQ(gradients[1]->y, 6.0F);
  EXPECT_FLOAT_EQ(gradients[1]->width, 188.0F);
  EXPECT_FLOAT_EQ(gradients[1]->height, 48.0F);
  EXPECT_FLOAT_EQ(gradients[1]->radius, 6.0F);
  EXPECT_EQ(gradients[1]->gradient_stops[0].color, (css::Color{255, 255, 255, 255}));
  EXPECT_EQ(gradients[2]->gradient_stops[0].color, (css::Color{0, 0, 255, 255}));

  Rasterizer raster(400, 120);
  raster.Clear(css::Color{255, 255, 255, 255});
  raster.Rasterize(list);

  // White interior, green border ring, white outside the rounded corner.
  EXPECT_EQ(Pixel(raster, 100, 30), (css::Color{255, 255, 255, 255}));
  const css::Color border = Pixel(raster, 2, 30);
  EXPECT_LT(border.r, 20);
  EXPECT_GT(border.g, 230);
  EXPECT_LT(border.b, 20);
  EXPECT_EQ(Pixel(raster, 0, 0), (css::Color{255, 255, 255, 255}));
  // The native-appearance <button> still honours the author gradient.
  const css::Color button = Pixel(raster, 60, 80);
  EXPECT_GT(button.b, 200);
  EXPECT_LT(button.r, 80);
}

TEST(PainterTest, PaddingBoxGradientLeavesBorderAreaToBackgroundColor)
{
  auto doc = html::Parser("<html><body style=\"margin:0;background:#ffffff\">"
                          "<div id=\"box\" style=\"width:40px;height:40px;"
                          "border:4px solid transparent;background-color:#ff0000;"
                          "background-image: linear-gradient(90deg, #0000ff, #0000ff);"
                          "background-clip: padding-box;background-origin: padding-box\">"
                          "</div></body></html>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 200);

  Painter painter(root.get());
  Rasterizer raster(100, 100);
  raster.Clear(css::Color{255, 255, 255, 255});
  raster.Rasterize(painter.Paint());

  // The padding box is blue; the 4px border area keeps the red background
  // colour and a transparent border is not painted (never black).
  EXPECT_EQ(Pixel(raster, 20, 20), (css::Color{0, 0, 255, 255}));
  EXPECT_EQ(Pixel(raster, 1, 20), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Pixel(raster, 20, 1), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Pixel(raster, 8, 20), (css::Color{0, 0, 255, 255}));
}

TEST(PainterTest, RelativeZIndexJoinsParentZOrder)
{
  // A relative-positioned box with an explicit z-index stays in flow for
  // layout but paints in the parent's z-order (CSS 2.1 §9.9).  The later green
  // box has a lower z-index, so the earlier red box remains on top where they
  // overlap; painting at tree position would show green.
  auto doc = html::Parser("<html><body style=\"margin:0\">"
                          "<div style=\"position:relative;z-index:2;width:40px;"
                          "height:40px;background:#ff0000\"></div>"
                          "<div style=\"position:relative;z-index:1;width:40px;"
                          "height:40px;background:#00ff00;margin-top:-40px\"></div>"
                          "</body></html>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 100);

  Painter painter(root.get());
  Rasterizer raster(60, 60);
  raster.Clear(css::Color{255, 255, 255, 255});
  raster.Rasterize(painter.Paint());
  EXPECT_EQ(Pixel(raster, 10, 10), (css::Color{255, 0, 0, 255}));
}

// <progress> / <meter> gauge painting: the content box is a light track and a
// bar shows the fraction (WHATWG HTML §15.5.14/§15.5.15 leave the widget
// appearance to the UA; this engine paints blue for progress and colours
// meters by gauge region: optimum green, suboptimal amber, poor red).  An
// indeterminate progress paints a fixed 30% bar starting at a quarter.
TEST(PainterTest, ProgressAndMeterPaintGaugeBars)
{
  auto doc = html::Parser(
                 "<body style=\"margin:0\">"
                 "<progress id=\"p\" value=\"50\" max=\"100\" "
                 "style=\"width:100px;height:10px\"></progress>"
                 "<meter id=\"m\" value=\"0.5\" min=\"0\" max=\"1\" "
                 "style=\"width:100px;height:10px\"></meter>"
                 "<progress id=\"ind\" style=\"width:100px;height:10px\"></progress>"
                 "<meter id=\"poor\" value=\"0.9\" min=\"0\" max=\"1\" low=\"0.5\" high=\"0.7\" "
                 "optimum=\"0.2\" style=\"width:100px;height:10px\"></meter>"
                 "<meter id=\"sub\" value=\"0.6\" min=\"0\" max=\"1\" low=\"0.5\" high=\"0.7\" "
                 "optimum=\"0.2\" style=\"width:100px;height:10px\"></meter>"
                 "</body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine layout(styles);
  std::unique_ptr<layout::LayoutBox> root = layout.BuildLayoutTree(*doc, 800);
  Painter painter(root.get());
  const DisplayList list = painter.Paint();

  const css::Color blue{0x1a, 0x73, 0xe8, 255};
  const css::Color green{0x2e, 0x9d, 0x47, 255};
  const css::Color amber{0xf0, 0xa0, 0x20, 255};
  const css::Color red{0xd9, 0x30, 0x30, 255};
  bool progress_half = false;
  bool meter_optimum = false;
  bool progress_indeterminate = false;
  bool meter_poor = false;
  bool meter_suboptimal = false;
  for (const DrawCommand& command : list.commands()) {
    if (command.type != CommandType::kFillRect || command.height < 9.9f ||
        command.height > 10.1f) {
      continue;
    }
    if (command.color == blue && std::fabs(command.width - 50.0f) < 0.01f) {
      progress_half = true;
    }
    if (command.color == green && std::fabs(command.width - 50.0f) < 0.01f) {
      meter_optimum = true;
    }
    if (command.color == blue && std::fabs(command.width - 30.0f) < 0.01f) {
      progress_indeterminate = true;
    }
    if (command.color == red && std::fabs(command.width - 90.0f) < 0.01f) {
      meter_poor = true;
    }
    if (command.color == amber && std::fabs(command.width - 60.0f) < 0.01f) {
      meter_suboptimal = true;
    }
  }
  EXPECT_TRUE(progress_half) << "determinate progress: value/max of the track width";
  EXPECT_TRUE(meter_optimum) << "meter value inside [low, high] with optimum inside: green";
  EXPECT_TRUE(progress_indeterminate) << "indeterminate progress: 30% bar";
  EXPECT_TRUE(meter_poor) << "meter value in the poor region (optimum below low): red";
  EXPECT_TRUE(meter_suboptimal) << "meter value in the suboptimal region: amber";
}

} // namespace
} // namespace neko::paint
