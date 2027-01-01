#include "neko/base/thread_pool.h"
#include "neko/css/parser.h"
#include "neko/dom/query.h"
#include "neko/html/parser.h"
#include "neko/image/image.h"
#include "neko/paint/rasterizer.h"
#include "neko/renderer/page.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace neko::renderer {
namespace {

TEST(PageTest, LoadAndDumpDom)
{
  Page page;
  const auto result =
      page.LoadHtml("<html><head><title>T</title></head><body><p>hi</p></body></html>");
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(page.document(), nullptr);
  EXPECT_EQ(page.document()->Title(), "T");
  EXPECT_NE(page.DumpDom().find("<p>hi</p>"), std::string::npos);
}

TEST(PageTest, LayoutAndDump)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><div>text</div></body>").has_value());
  page.Layout(800);
  ASSERT_NE(page.layout_root(), nullptr);
  const std::string dump = page.DumpLayoutTree();
  EXPECT_NE(dump.find("<body>"), std::string::npos);
  EXPECT_NE(dump.find("<div>"), std::string::npos);
}

// Page scripts read the viewport (window.innerHeight, vh units,
// IntersectionObserver) before the first frame lays the page out.  The
// engine-default height must be non-zero from construction: Layout(width)
// with the default 0 height used to report innerHeight 0 for the whole load.
TEST(PageTest, DefaultViewportHeightIsNonZeroBeforeLayout)
{
  Page page;
  EXPECT_GT(page.viewport_css_height(), 0.0F);
  EXPECT_GT(page.viewport_css_width(), 0.0F);
  ASSERT_TRUE(page.LoadHtml("<body><div>text</div></body>").has_value());
  EXPECT_GT(page.viewport_css_height(), 0.0F);
  page.Layout(800);
  EXPECT_GT(page.viewport_css_height(), 0.0F);
}

// Web-font fetch claims are per-document and one-shot: the post-script
// stylesheet pass re-runs the same @font-face scan, and a URL that already
// failed (jd.com's fonts live on a host whose DNS record is gone) must not be
// re-fetched — or re-warned — once per pass.
TEST(PageTest, WebFontClaimsAreRecordedOnce)
{
  Page page;
  EXPECT_TRUE(page.ClaimWebFont("https://cdn.example.com/a.woff2"));
  EXPECT_FALSE(page.ClaimWebFont("https://cdn.example.com/a.woff2"));
  // Claimed (attempted) is distinct from loaded.
  EXPECT_FALSE(page.HasWebFont("https://cdn.example.com/a.woff2"));
  EXPECT_TRUE(page.ClaimWebFont("https://cdn.example.com/b.woff2"));
}

// CSS background-repeat tiles the image at its natural size along the
// repeated axis (news.cctv.com paints sections with 1px strips tiled
// repeat-x; the old unconditional cover draw stretched one pixel across the
// whole box and smeared the page into a flat color).
TEST(PageTest, BackgroundRepeatXTilesAtNaturalSize)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"margin:0;background:#ffffff\">"
                            "<div style=\"width:100px;height:40px;"
                            "background:url(t.png) repeat-x left top\"></div>"
                            "</body></html>")
                  .has_value());
  dom::Element* div = dom::QuerySelector(*page.document(), "div");
  ASSERT_NE(div, nullptr);
  // A 3x2 tile with one distinct color per column: red, green, blue.
  image::Image tile;
  tile.width = 3;
  tile.height = 2;
  tile.rgba.assign(3 * 2 * 4, 255);
  const auto set_pixel = [&tile](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
    const std::size_t o = (static_cast<std::size_t>(y) * 3 + static_cast<std::size_t>(x)) * 4;
    tile.rgba[o] = r;
    tile.rgba[o + 1] = g;
    tile.rgba[o + 2] = b;
  };
  for (int y = 0; y < 2; ++y) {
    set_pixel(0, y, 255, 0, 0);
    set_pixel(1, y, 0, 255, 0);
    set_pixel(2, y, 0, 0, 255);
  }
  page.SetElementImage(*div, std::move(tile));
  page.Layout(200);
  paint::Rasterizer raster = page.Rasterize(200, 60);
  const auto pixel = [&raster](std::size_t x, std::size_t y) {
    const std::size_t p = (y * static_cast<std::size_t>(raster.width()) + x) * 4;
    return std::array<uint8_t, 3>{
        raster.pixels()[p], raster.pixels()[p + 1], raster.pixels()[p + 2]};
  };
  // Columns repeat every 3px across the 100px box.
  EXPECT_EQ(pixel(0, 0), (std::array<uint8_t, 3>{255, 0, 0}));
  EXPECT_EQ(pixel(1, 0), (std::array<uint8_t, 3>{0, 255, 0}));
  EXPECT_EQ(pixel(2, 0), (std::array<uint8_t, 3>{0, 0, 255}));
  EXPECT_EQ(pixel(3, 0), (std::array<uint8_t, 3>{255, 0, 0}));  // tiled
  EXPECT_EQ(pixel(50, 1), (std::array<uint8_t, 3>{0, 0, 255})); // 50 % 3 == 2
  // repeat-x tiles the 2px row only; below it the white canvas shows through.
  EXPECT_EQ(pixel(50, 20), (std::array<uint8_t, 3>{255, 255, 255}));
}

// A 1px-wide strip repeated along x is rendered as one stretched draw (every
// column of the source is the same) — but only for that 2px row; the old bug
// was stretching it across the whole box in both axes.
TEST(PageTest, OnePixelBackgroundStripStaysInItsRow)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"margin:0;background:#ffffff\">"
                            "<div style=\"width:100px;height:40px;"
                            "background:url(s.png) repeat-x left top\"></div>"
                            "</body></html>")
                  .has_value());
  dom::Element* div = dom::QuerySelector(*page.document(), "div");
  ASSERT_NE(div, nullptr);
  image::Image strip;
  strip.width = 1;
  strip.height = 2;
  strip.rgba.assign(1 * 2 * 4, 255);
  for (std::size_t i = 0; i < 2; ++i) {
    strip.rgba[i * 4] = 0;
    strip.rgba[i * 4 + 1] = 200;
    strip.rgba[i * 4 + 2] = 0;
  }
  page.SetElementImage(*div, std::move(strip));
  page.Layout(200);
  paint::Rasterizer raster = page.Rasterize(200, 60);
  const auto pixel = [&raster](std::size_t x, std::size_t y) {
    const std::size_t p = (y * static_cast<std::size_t>(raster.width()) + x) * 4;
    return std::array<uint8_t, 3>{
        raster.pixels()[p], raster.pixels()[p + 1], raster.pixels()[p + 2]};
  };
  EXPECT_EQ(pixel(50, 0), (std::array<uint8_t, 3>{0, 200, 0}));
  EXPECT_EQ(pixel(50, 1), (std::array<uint8_t, 3>{0, 200, 0}));
  EXPECT_EQ(pixel(50, 2), (std::array<uint8_t, 3>{255, 255, 255}));
}

TEST(PageTest, RasterizeProducesImage)
{
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div style=\"background-color:#ff0000;width:100px;height:50px\">x</div>"
                    "</body>")
          .has_value());
  page.Layout(400);
  paint::Rasterizer image = page.Rasterize(400, 300);
  EXPECT_EQ(image.width(), 400);
  EXPECT_EQ(image.height(), 300);

  // The red div is at (8,8) sized 100x50.
  const std::size_t offset = (static_cast<std::size_t>(20) * 400 + 50) * 4;
  EXPECT_EQ(image.pixels()[offset], 255);
  EXPECT_EQ(image.pixels()[offset + 1], 0);
  EXPECT_EQ(image.pixels()[offset + 2], 0);
}

TEST(PageTest, BoxShadowPaintsSoftShadowAroundTheBox)
{
  // End to end: box-shadow is parsed, becomes a paint command and rasterizes
  // as a soft shadow below the box (CSS Backgrounds 3 §7.2).
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0;padding:20px;background-color:#ffffff\">"
                            "<div style=\"width:40px;height:20px;"
                            "background-color:#ffffff;box-shadow:0 6px 6px #000000\">"
                            "</div></body>")
                  .has_value());
  page.Layout(120, 80);
  paint::Rasterizer image = page.Rasterize(120, 80);
  const auto pixel = [&](std::size_t x, std::size_t y) {
    const std::size_t offset = (y * 120 + x) * 4;
    return std::array<uint8_t, 4>{image.pixels()[offset],
                                  image.pixels()[offset + 1],
                                  image.pixels()[offset + 2],
                                  image.pixels()[offset + 3]};
  };
  // The box (20,20)-(60,40) is white and covers the shadow behind it; above it
  // nothing was painted.
  EXPECT_EQ(pixel(40, 10), (std::array<uint8_t, 4>{255, 255, 255, 255}));
  EXPECT_EQ(pixel(40, 30), (std::array<uint8_t, 4>{255, 255, 255, 255}));
  // Just below the box the shadow darkens the background...
  const auto near = pixel(40, 43);
  EXPECT_LT(near[0], 255) << "shadow must paint below the box";
  // ...and it fades with distance (blur).
  const auto mid = pixel(40, 48);
  const auto far = pixel(40, 55);
  EXPECT_LT(near[0], mid[0]);
  EXPECT_LT(mid[0], far[0]);
  EXPECT_EQ(far[0], 255) << "beyond the blur support nothing is painted";
}

TEST(PageTest, InlineSvgRasterizesIntoItsBox)
{
  // Inline SVG is a replaced element: the renderer rasterizes the subtree
  // through the standalone SVG rasterizer (the icon used to reserve its box
  // but paint nothing).
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<svg width=\"16\" height=\"16\">"
                            "<rect width=\"16\" height=\"16\" fill=\"#ff0000\"/>"
                            "</svg></body>")
                  .has_value());
  page.Layout(100, 100);
  paint::Rasterizer image = page.Rasterize(40, 40);
  const std::size_t offset = (static_cast<std::size_t>(8) * 40 + 8) * 4;
  EXPECT_EQ(image.pixels()[offset], 255) << "the red <rect> must be painted";
  EXPECT_EQ(image.pixels()[offset + 1], 0);
  EXPECT_EQ(image.pixels()[offset + 2], 0);
  EXPECT_EQ(image.pixels()[offset + 3], 255);
}

TEST(PageTest, InlineSvgRasterizesAtItsUsedCssSize)
{
  // No width/height attributes: the serialized document is given the box's
  // used size, so CSS-sized icons rasterize at their real pixel size (the
  // standalone rasterizer only reads the attributes).
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<style>#icon{width:24px;height:24px}</style>"
                            "<svg id=\"icon\">"
                            "<rect width=\"100%\" height=\"100%\" fill=\"#ff8800\"/>"
                            "</svg></body>")
                  .has_value());
  page.Layout(100, 100);
  paint::Rasterizer image = page.Rasterize(40, 40);
  const std::size_t offset = (static_cast<std::size_t>(12) * 40 + 12) * 4;
  EXPECT_EQ(image.pixels()[offset], 255);
  EXPECT_EQ(image.pixels()[offset + 1], 136) << "#ff8800 painted at 24x24";
  EXPECT_EQ(image.pixels()[offset + 2], 0);
}

TEST(PageTest, InlineSvgWithViewBoxFitsContentAndResizesAfterRasterization)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style='margin:0'><div style='padding:8px'>"
                            "<svg viewBox='0 0 12 12' style='vertical-align:top'>"
                            "<rect width='12' height='12' fill='#2277aa'/>"
                            "</svg></div></body>")
                  .has_value());
  for (int width : {40, 64, 36}) {
    SCOPED_TRACE(width);
    page.Layout(static_cast<float>(width), 80);
    const auto image = page.Rasterize(80, 80);
    const auto red = [&](int x, int y) {
      return image.pixels()[static_cast<std::size_t>(y * 80 + x) * 4];
    };
    EXPECT_EQ(red(9, 9), 0x22);
    EXPECT_EQ(red(width - 10, width - 10), 0x22);
    EXPECT_EQ(red(width - 6, 10), 255);
    EXPECT_EQ(red(10, width - 6), 255);
  }
}

TEST(PageTest, InlineSvgHonorsCssFillAndFillNone)
{
  // Stylesheet `fill` participates in inline-SVG painting (attribute values
  // lose to the cascade; `none` disables the paint).  codeberg-style icon
  // sheets drive their Octicons this way.
  {
    Page page;
    ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                              "<style>#icon rect{fill:#ff0000}</style>"
                              "<svg id=\"icon\" width=\"10\" height=\"10\">"
                              "<rect width=\"10\" height=\"10\" fill=\"#00ff00\"/>"
                              "</svg></body>")
                    .has_value());
    page.Layout(100, 100);
    paint::Rasterizer image = page.Rasterize(40, 40);
    const std::size_t offset = (static_cast<std::size_t>(12) * 40 + 5) * 4;
    EXPECT_EQ(image.pixels()[offset], 255) << "the CSS fill wins over the attribute";
    EXPECT_EQ(image.pixels()[offset + 1], 0);
  }
  {
    Page page;
    ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                              "<style>#icon rect{fill:none}</style>"
                              "<svg id=\"icon\" width=\"10\" height=\"10\">"
                              "<rect width=\"10\" height=\"10\" fill=\"#00ff00\"/>"
                              "</svg></body>")
                    .has_value());
    page.Layout(100, 100);
    paint::Rasterizer image = page.Rasterize(40, 40);
    const std::size_t offset = (static_cast<std::size_t>(12) * 40 + 5) * 4;
    EXPECT_EQ(image.pixels()[offset], 255) << "fill:none leaves the canvas background";
    EXPECT_EQ(image.pixels()[offset + 1], 255);
    EXPECT_EQ(image.pixels()[offset + 2], 255);
  }
}

TEST(PageTest, InlineSvgCssStrokePaintsTheOutline)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<style>#icon rect{fill:none;stroke:#0000ff;stroke-width:4}</style>"
                            "<svg id=\"icon\" width=\"10\" height=\"10\">"
                            "<rect x=\"2\" y=\"2\" width=\"6\" height=\"6\"/>"
                            "</svg></body>")
                  .has_value());
  page.Layout(100, 100);
  paint::Rasterizer image = page.Rasterize(40, 40);
  // The icon sits on the text baseline (its 10px box occupies roughly rows
  // 6..13). Search the outline region instead of requiring exact edge
  // coverage, which varies with platform rasterization and antialiasing.
  bool found_blue_stroke = false;
  for (std::size_t y = 5; y < 15; ++y) {
    for (std::size_t x = 0; x < 12; ++x) {
      const std::size_t pixel = (y * 40 + x) * 4;
      if (image.pixels()[pixel + 2] > image.pixels()[pixel] &&
          image.pixels()[pixel + 2] > image.pixels()[pixel + 1]) {
        found_blue_stroke = true;
      }
    }
  }
  const std::size_t centre = (static_cast<std::size_t>(11) * 40 + 5) * 4;
  EXPECT_TRUE(found_blue_stroke) << "blue stroke painted around the outline";
  EXPECT_EQ(image.pixels()[centre], 255) << "fill:none centre stays white (background)";
  EXPECT_EQ(image.pixels()[centre + 1], 255);
  EXPECT_EQ(image.pixels()[centre + 2], 255);
}

TEST(PageTest, InlineSvgResolvesCurrentColor)
{
  // codeberg's Octicons and bilibili's trigger icons colour their paths with
  // `fill="currentColor"`; the standalone rasterizer has no cascade, so the
  // serializer substitutes the computed color.  The icon sits on the text
  // baseline, so the sample point is inside the lower half of its box.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<svg width=\"10\" height=\"10\" style=\"color:#00ff00\">"
                            "<rect width=\"10\" height=\"10\" fill=\"currentColor\"/>"
                            "</svg></body>")
                  .has_value());
  page.Layout(100, 100);
  paint::Rasterizer image = page.Rasterize(40, 40);
  const std::size_t offset = (static_cast<std::size_t>(12) * 40 + 5) * 4;
  EXPECT_EQ(image.pixels()[offset], 0);
  EXPECT_EQ(image.pixels()[offset + 1], 255) << "currentColor resolved to the CSS color";
  EXPECT_EQ(image.pixels()[offset + 2], 0);
}

TEST(PageTest, ContentHeightIncludesOverflowingDescendants)
{
  // Gitea's `body{height:100%}` clamps the body box to the viewport, but the
  // document still scrolls to its content; the scroll extent (and full-page
  // screenshots) must look past the root box.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html style=\"height:100px\">"
                            "<body style=\"margin:0;height:100%\">"
                            "<div style=\"height:300px\"></div></body></html>")
                  .has_value());
  page.Layout(100, 100);
  ASSERT_NE(page.layout_root(), nullptr);
  EXPECT_LE(page.layout_root()->height, 120.0f) << "the root box itself stays pinned";
  EXPECT_GE(page.ContentHeight(), 300.0f) << "overflowing content still defines the scroll extent";
}

// Inline-block inner boxes already carry absolute coordinates (layout.cpp's
// TranslateBox).  AccumulateContentBottom used to add the inline box's offset
// again when recursing, so a footer nested that way doubled its contribution:
// on baidu.com that reported 2075px of content where the boxes end at 841.
TEST(PageTest, ContentHeightDoesNotDoubleCountInlineBlockOffsets)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<div style=\"height:500px\"></div>"
                            "<div><span style=\"display:inline-block;width:10px;"
                            "height:50px\"></span></div></body>")
                  .has_value());
  page.Layout(100, 100);
  ASSERT_NE(page.layout_root(), nullptr);
  EXPECT_GE(page.ContentHeight(), 550.0f);
  EXPECT_LT(page.ContentHeight(), 700.0f) << "the inline-block offset is counted once";
}

TEST(PageTest, ContentHeightFollowsTheRootOnNormalPages)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<div style=\"height:50px\"></div></body>")
                  .has_value());
  page.Layout(100, 100);
  ASSERT_NE(page.layout_root(), nullptr);
  EXPECT_FLOAT_EQ(page.ContentHeight(), page.layout_root()->height);
}

TEST(PageTest, FocusedCaretGeometryIsThreadSafeAndInputOnly)
{
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body><input id=\"field\" value=\"hello\"><div id=\"box\">text</div></body>")
          .has_value());
  dom::Element* input = dom::QuerySelector(*page.document(), "#field");
  dom::Element* div = dom::QuerySelector(*page.document(), "#box");
  ASSERT_NE(input, nullptr);
  ASSERT_NE(div, nullptr);

  EXPECT_FALSE(page.FocusedCaretGeometry().has_value());
  page.SetFocusedElement(input);
  EXPECT_FALSE(page.FocusedCaretGeometry().has_value());

  page.Layout(400, 300);
  const auto input_caret = page.FocusedCaretGeometry();
  ASSERT_TRUE(input_caret.has_value());
  EXPECT_GT(input_caret->height, 0);

  page.SetFocusedElement(div);
  EXPECT_FALSE(page.FocusedCaretGeometry().has_value());
}

// The caret is drawn at the control's selection offset, not always at the
// end of the value; empty controls and <textarea> have a caret too (the input
// method is gated on this geometry).
TEST(PageTest, CaretFollowsTheSelectionAndSupportsEmptyControls)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><input id=\"empty\">"
                            "<textarea id=\"area\"></textarea>"
                            "<input id=\"value\" value=\"abcd\"></body>")
                  .has_value());
  page.Layout(400, 300);
  dom::Element* empty = dom::QuerySelector(*page.document(), "#empty");
  dom::Element* area = dom::QuerySelector(*page.document(), "#area");
  dom::Element* value = dom::QuerySelector(*page.document(), "#value");
  ASSERT_NE(empty, nullptr);
  ASSERT_NE(area, nullptr);
  ASSERT_NE(value, nullptr);

  page.SetFocusedElement(empty);
  const auto empty_caret = page.FocusedCaretGeometry();
  ASSERT_TRUE(empty_caret.has_value());
  EXPECT_GT(empty_caret->height, 0);

  page.SetFocusedElement(area);
  const auto area_caret = page.FocusedCaretGeometry();
  ASSERT_TRUE(area_caret.has_value());
  EXPECT_GT(area_caret->height, 0);

  page.SetFocusedElement(value);
  value->EnsureTextControlState().selection_start = 4;
  value->EnsureTextControlState().selection_end = 4;
  const auto end_caret = page.FocusedCaretGeometry();
  ASSERT_TRUE(end_caret.has_value());

  value->EnsureTextControlState().selection_start = 0;
  value->EnsureTextControlState().selection_end = 0;
  const auto start_caret = page.FocusedCaretGeometry();
  ASSERT_TRUE(start_caret.has_value());
  EXPECT_LT(start_caret->x, end_caret->x);

  value->EnsureTextControlState().selection_start = 2;
  value->EnsureTextControlState().selection_end = 2;
  const auto middle_caret = page.FocusedCaretGeometry();
  ASSERT_TRUE(middle_caret.has_value());
  EXPECT_GT(middle_caret->x, start_caret->x);
  EXPECT_LT(middle_caret->x, end_caret->x);
}

TEST(PageTest, HoverStyleInvalidatesCachedRaster)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"background-color:#ffffff\"><style>"
                            "#target { background-color:#ff0000;width:100px;height:50px }"
                            "#target:hover { background-color:#0000ff }"
                            "#target:active { background-color:#00ff00 }</style>"
                            "<div id=\"target\"></div></body>")
                  .has_value());
  page.Layout(400, 300);
  dom::Element* target = dom::QuerySelector(*page.document(), "#target");
  ASSERT_NE(target, nullptr);

  const std::uint64_t before_hover = page.layout_version();
  page.SetHoveredElement(target);
  EXPECT_GT(page.layout_version(), before_hover);
  paint::Rasterizer hovered = page.Rasterize(400, 300);
  const std::size_t offset = (static_cast<std::size_t>(20) * 400 + 50) * 4;
  EXPECT_EQ(hovered.pixels()[offset], 0);
  EXPECT_EQ(hovered.pixels()[offset + 1], 0);
  EXPECT_EQ(hovered.pixels()[offset + 2], 255);

  const std::uint64_t before_active = page.layout_version();
  page.SetActiveElement(target);
  EXPECT_GT(page.layout_version(), before_active);
  paint::Rasterizer active = page.Rasterize(400, 300);
  EXPECT_EQ(active.pixels()[offset], 0);
  EXPECT_EQ(active.pixels()[offset + 1], 255);
  EXPECT_EQ(active.pixels()[offset + 2], 0);

  page.SetActiveElement(nullptr);
  const std::uint64_t before_clear = page.layout_version();
  page.SetHoveredElement(nullptr);
  EXPECT_GT(page.layout_version(), before_clear);
  paint::Rasterizer unhovered = page.Rasterize(400, 300);
  EXPECT_EQ(unhovered.pixels()[offset], 255);
  EXPECT_EQ(unhovered.pixels()[offset + 1], 0);
  EXPECT_EQ(unhovered.pixels()[offset + 2], 0);
}

TEST(PageTest, ComputedStyleRejectsElementRemovedFromDocument)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><div id=\"target\"></div></body>").has_value());
  dom::Element* target = dom::QuerySelector(*page.document(), "#target");
  ASSERT_NE(target, nullptr);

  style::ComputedStyle computed_style;
  std::string tag_name;
  ASSERT_TRUE(page.TryGetComputedStyle(target, computed_style, tag_name));
  EXPECT_EQ(tag_name, "div");

  dom::Element* body = dom::QuerySelector(*page.document(), "body");
  ASSERT_NE(body, nullptr);
  std::unique_ptr<dom::Node> removed = body->RemoveChild(target);
  ASSERT_NE(removed, nullptr);
  removed.reset();

  EXPECT_FALSE(page.TryGetComputedStyle(target, computed_style, tag_name));
}

// The device scale factor (HiDPI): the frame is rasterized at CSS pixels x zoom x
// device scale, while layout and the CSS viewport stay in CSS pixels.  Before this
// existed the frame was rasterized at logical size and the window system scaled it
// up, which is why text was blurry on a HiDPI display.
// The scoped restyle (attribute/class mutation batches) rebuilds layout ONLY
// when a computed style actually changed; a no-op mutation keeps the cached
// layout and display list (observable via the layout version).
TEST(PageTest, ReapplyStylesForSkipsLayoutWhenNothingChanged)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<style>.boom { color: #ff0000 }</style>"
                            "<body><div id=\"x\">hi</div></body>")
                  .has_value());
  page.Layout(200, 100);
  dom::Element* x = dom::QuerySelector(*page.document(), "#x");
  ASSERT_NE(x, nullptr);
  const std::uint64_t before = page.layout_version();

  // A class matching no rule: nothing in the cascade changes, so no relayout.
  x->SetAttribute("class", "nothing");
  EXPECT_FALSE(page.ReapplyStylesFor({x}));
  EXPECT_EQ(page.layout_version(), before);

  // A class that styles the element: relayout follows.
  x->SetAttribute("class", "boom");
  EXPECT_TRUE(page.ReapplyStylesFor({x}));
  EXPECT_GT(page.layout_version(), before);
}

// Geometry queries (offsetWidth, getBoundingClientRect, IntersectionObserver
// entries) used to rebuild the whole layout tree whenever they found a stale
// one -- once per read.  A page that reads geometry in a loop over many
// elements then paid a full layout per element.  The tree is now reused until
// something actually invalidates it, which the layout version reports.
TEST(PageTest, RepeatedGeometryQueriesDoNotRelayout)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><div id=\"a\" style=\"width:40px;height:10px\">a</div>"
                            "<div id=\"b\" style=\"width:60px;height:20px\">b</div></body>")
                  .has_value());
  page.Layout(200, 100);
  dom::Element* a = dom::QuerySelector(*page.document(), "#a");
  dom::Element* b = dom::QuerySelector(*page.document(), "#b");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);

  const std::uint64_t before = page.layout_version();
  const auto first = page.ElementBoxGeometry(*a);
  ASSERT_TRUE(first.has_value());
  EXPECT_FLOAT_EQ(first->width, 40.0f);
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(page.ElementBoxGeometry(*a).has_value());
    ASSERT_TRUE(page.ElementBoxGeometry(*b).has_value());
    (void)page.ContentHeight();
  }
  EXPECT_EQ(page.layout_version(), before) << "reads of a current tree must not relayout";

  // A style change invalidates the tree, so the next read sees the new size.
  a->SetAttribute("style", "width:80px;height:10px");
  EXPECT_TRUE(page.ReapplyStylesFor({a}));
  const auto after = page.ElementBoxGeometry(*a);
  ASSERT_TRUE(after.has_value());
  EXPECT_FLOAT_EQ(after->width, 80.0f);
}

TEST(PageTest, LinksInBlockChildrenOfInlineWrappersRemainHitTestable)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style='margin:0;text-align:center'><span>"
                            "<div><a href='a' id=a style='display:inline-block'>About</a></div>"
                            "<p style='margin:16px 0'><a href='b' id=b>Terms</a></p>"
                            "</span></body>")
                  .has_value());
  page.Layout(640, 200);
  const auto* a = dom::QuerySelector(*page.document(), "#a");
  const auto* b = dom::QuerySelector(*page.document(), "#b");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  const auto first = page.ElementBoxGeometry(*a);
  const auto second = page.ElementBoxGeometry(*b);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_FLOAT_EQ(first->x + first->width / 2, 320);
  EXPECT_FLOAT_EQ(second->x + second->width / 2, 320);
  EXPECT_GE(second->y, first->y + first->height + 16);
  EXPECT_EQ(page.ElementAt(320, first->y + first->height / 2), a);
  EXPECT_EQ(page.ElementAt(320, second->y + second->height / 2), b);
}

// pointer-events: none (CSS UI 4 §6.6): decorative overlays must be
// transparent to hit testing so clicks reach the real control underneath.
// baidu.com's chat-input wrapper layers (box-shadow/border/anime) cover the
// search <textarea> full-bleed with pointer-events:none -- without it every
// click on the search box landed on the decoration and the box could never
// be focused (kaom/baidu triage).
TEST(PageTest, PointerEventsNoneIsTransparentToHitTesting)
{
  const std::string html =
      "<body style=\"margin:0\">"
      "<div style=\"position:relative;width:200px;height:100px\">"
      "<textarea id=\"box\" style=\"width:200px;height:100px\"></textarea>"
      "<div id=\"veil\" style=\"position:absolute;top:0;right:0;bottom:0;left:0;"
      "pointer-events:none\"></div>"
      "</div></body>";
  Page page;
  ASSERT_TRUE(page.LoadHtml(html).has_value());
  page.Layout(200, 100);
  const dom::Element* hit = page.ElementAt(100, 50);
  ASSERT_NE(hit, nullptr);
  EXPECT_EQ(hit->GetAttribute("id").value_or(""), "box")
      << "the click must pass through the pointer-events:none veil";

  // Counter-case: without the property the veil eats the click (it paints on
  // top), which is the engine behaviour the property overrides.
  const std::string plain =
      "<body style=\"margin:0\">"
      "<div style=\"position:relative;width:200px;height:100px\">"
      "<textarea id=\"box\" style=\"width:200px;height:100px\"></textarea>"
      "<div id=\"veil\" style=\"position:absolute;top:0;right:0;bottom:0;left:0\"></div>"
      "</div></body>";
  Page page2;
  ASSERT_TRUE(page2.LoadHtml(plain).has_value());
  page2.Layout(200, 100);
  const dom::Element* hit2 = page2.ElementAt(100, 50);
  ASSERT_NE(hit2, nullptr);
  EXPECT_EQ(hit2->GetAttribute("id").value_or(""), "veil");
}

// Floats paint (and therefore must hit-test) above the in-flow block
// background.  baidu.com places its AI search input wrapper in a float; before
// the renderer walked box.floats, the box rendered but every click fell
// through to the form wrapper, so the search button could never be activated.
TEST(PageTest, FloatedControlsAreHitTestable)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<div id=\"bar\" style=\"width:400px;height:100px\">"
                            "<div id=\"float\" style=\"float:left;width:200px;height:100px\">"
                            "<button id=\"go\" style=\"width:100px;height:40px\">Go</button>"
                            "</div></div></body>")
                  .has_value());
  page.Layout(400, 100);
  const dom::Element* hit = page.ElementAt(50, 20);
  ASSERT_NE(hit, nullptr);
  EXPECT_EQ(hit->GetAttribute("id").value_or(""), "go");
}

// A descendant can re-enable hit testing inside a pointer-events:none
// subtree (the property is inherited; pointer-events:auto opts back in).
TEST(PageTest, PointerEventsAutoChildIsHittableInsideNoneSubtree)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<div id=\"veil\" style=\"position:relative;width:200px;height:100px;"
                            "pointer-events:none\">"
                            "<div id=\"inner\" style=\"position:absolute;left:0;top:0;width:50px;"
                            "height:50px;pointer-events:auto\"></div>"
                            "</div></body>")
                  .has_value());
  page.Layout(200, 100);
  const dom::Element* inner = page.ElementAt(25, 25);
  ASSERT_NE(inner, nullptr);
  EXPECT_EQ(inner->GetAttribute("id").value_or(""), "inner");
  // Outside the re-enabled child the subtree stays transparent: the body
  // (background) is the target, not the veil.
  const dom::Element* outside = page.ElementAt(150, 80);
  EXPECT_NE(outside != nullptr ? outside->GetAttribute("id").value_or("") : "", "veil");
}

// position: fixed content draws at its viewport position regardless of the
// scroll offset the raster runs at, while ordinary content scrolls away.
TEST(PageTest, FixedContentStaysPinnedWhenScrolled)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<div id=\"fx\" style=\"position:fixed;left:0;top:0;width:100px;"
                            "height:20px;background:#ff0000\"></div>"
                            "<div style=\"width:100px;height:20px;background:#00ff00\"></div>"
                            "<div style=\"height:2000px\"></div></body>")
                  .has_value());
  page.Layout(200, 100);
  const paint::Rasterizer raster = page.Rasterize(200, 100, /*y_offset=*/50);
  EXPECT_FALSE(page.CanScrollBlit(page.layout_version()));
  const auto pixel = [&raster](std::size_t x, std::size_t y) {
    const std::size_t p = (y * static_cast<std::size_t>(raster.width()) + x) * 4;
    return std::array<uint8_t, 3>{
        raster.pixels()[p], raster.pixels()[p + 1], raster.pixels()[p + 2]};
  };
  // The fixed red bar is still at the top of the viewport...
  EXPECT_EQ(pixel(5, 5), (std::array<uint8_t, 3>{255, 0, 0}));
  // ...while the green block (document y 0..20) scrolled off the top.
  EXPECT_EQ(pixel(5, 25), (std::array<uint8_t, 3>{255, 255, 255}));
}

// Hit-testing speaks document coordinates (screen + scroll); a fixed box is
// laid out at its scroll-0 viewport position, so it must be found at
// viewport y + scroll.
TEST(PageTest, HitTestingFollowsStackingOrderAcrossNestedContexts)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml(R"HTML(
    <style>
      body {margin:0}
      #back {position:fixed; top:0; left:0; z-index:-1; width:100vw; height:100vh}
      main {width:200px; height:100px}
      .overlay {position:absolute; top:0; left:50px; width:40px; height:40px}
    </style>
    <div id="back"></div>
    <main id="menu"></main>
    <div class="overlay" style="z-index:5" id="front"></div>
    <div class="overlay" style="z-index:2">
      <div id="nested" style="position:absolute;z-index:20;width:40px;height:40px"></div>
    </div>)HTML")
                  .has_value());
  page.Layout(300, 150);
  EXPECT_EQ(page.ElementAt(20, 20), dom::QuerySelector(*page.document(), "#menu"));
  EXPECT_EQ(page.ElementAt(60, 20), dom::QuerySelector(*page.document(), "#front"));
  EXPECT_EQ(page.ElementAt(250, 125), dom::QuerySelector(*page.document(), "#back"));
}

TEST(PageTest, HitTestingSkipsClippedAndInvisibleContent)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml(R"HTML(
    <body style="margin:0">
    <div id="outer" style="width:120px;height:120px">
      <div style="width:40px;height:40px;overflow:hidden">
        <div id="wide" style="width:100px;height:100px"></div>
      </div>
      <div style="visibility:hidden;width:100px;height:50px">
        <div id="visible" style="visibility:visible;width:20px;height:20px"></div>
      </div>
    </div>)HTML")
                  .has_value());
  page.Layout(300, 150);
  EXPECT_EQ(page.ElementAt(10, 10), dom::QuerySelector(*page.document(), "#wide"));
  EXPECT_EQ(page.ElementAt(80, 10), dom::QuerySelector(*page.document(), "#outer"));
  EXPECT_EQ(page.ElementAt(80, 50), dom::QuerySelector(*page.document(), "#outer"));
  EXPECT_EQ(page.ElementAt(10, 50), dom::QuerySelector(*page.document(), "#visible"));
}

TEST(PageTest, FixedContentHitTestsAtViewportPlusScroll)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<div id=\"fx\" style=\"position:fixed;left:0;top:0;width:100px;"
                            "height:20px\"></div>"
                            "<div style=\"height:2000px\"></div></body>")
                  .has_value());
  page.Layout(200, 100);
  (void)page.Rasterize(200, 100, /*y_offset=*/50);

  const dom::Element* hit = page.ElementAt(5, 55); // screen y=5 + scroll 50
  ASSERT_NE(hit, nullptr);
  EXPECT_EQ(hit->GetAttribute("id").value_or(""), "fx");
  // The fixed box is not at document y=5 (that is 55px above the current
  // viewport top): the hit resolves to the in-flow filler instead.
  const dom::Element* miss = page.ElementAt(5, 5);
  ASSERT_NE(miss, nullptr);
  EXPECT_NE(miss->GetAttribute("id").value_or(""), "fx");
}

TEST(PageTest, ViewportUnitsAndMediaQueriesFollowTheCssViewport)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml(R"HTML(
    <style>
      body { margin: 0 }
      #box { width: 50vw; height: calc(100vh - 10px) }
      @media only screen and (max-width: 600px) { #box { width: 75vw } }
    </style>
    <div id="box"></div>)HTML")
                  .has_value());
  dom::Element* box = dom::QuerySelector(*page.document(), "#box");
  ASSERT_NE(box, nullptr);
  const auto check = [&](float width, float height, float expected_width, float expected_height) {
    page.Layout(width, height);
    const auto rect = page.ElementBoxGeometry(*box);
    ASSERT_TRUE(rect.has_value());
    EXPECT_FLOAT_EQ(rect->width, expected_width);
    EXPECT_FLOAT_EQ(rect->height, expected_height);
  };
  check(1280, 860, 640, 850);
  check(480, 720, 360, 710);
  check(960, 720, 480, 710);
  page.SetDeviceScaleFactor(2.0f);
  check(960, 720, 720, 700);
}

TEST(PageTest, DeviceScaleFactorScalesTheFrameButNotTheCssViewport)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body><div id=\"box\" style=\"width:100px;height:50px\">"
                            "</div></body></html>")
                  .has_value());

  page.SetDeviceScaleFactor(1.0f);
  page.Layout(800.0f, 600.0f);
  EXPECT_FLOAT_EQ(page.viewport_css_width(), 800.0f);
  dom::Element* box = dom::QuerySelector(*page.document(), "#box");
  ASSERT_NE(box, nullptr);
  const std::optional<ElementGeometry> at_one = page.ElementBoxGeometry(*box);
  ASSERT_TRUE(at_one.has_value());

  page.SetDeviceScaleFactor(2.0f);
  page.Layout(800.0f, 600.0f);
  // The CSS viewport is unchanged (a 2x display does not show half the page)...
  EXPECT_FLOAT_EQ(page.viewport_css_width(), 400.0f);
  // ...while every geometry query reports frame pixels, i.e. twice as many.
  const std::optional<ElementGeometry> at_two = page.ElementBoxGeometry(*box);
  ASSERT_TRUE(at_two.has_value());
  EXPECT_FLOAT_EQ(at_two->width, at_one->width * 2.0f);
  EXPECT_FLOAT_EQ(at_two->height, at_one->height * 2.0f);
  // Hit-testing goes through the same conversion: the point that found the box at
  // scale 1 finds it at scale 2 when expressed in frame pixels.
  const dom::Element* hit = page.ElementAt(at_two->x + 1.0f, at_two->y + 1.0f);
  ASSERT_NE(hit, nullptr);
  EXPECT_EQ(hit->GetAttribute("id").value_or(""), "box");

  page.SetDeviceScaleFactor(1.0f);
  EXPECT_FLOAT_EQ(page.viewport_css_width(), 800.0f);
}

TEST(PageTest, BodyZoomScalesLayoutAndPaint)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"zoom:0.5;background-color:#ffffff\">"
                            "<div style=\"background-color:#ff0000;width:100px;height:50px\"></div>"
                            "</body>")
                  .has_value());
  page.Layout(400, 300);
  paint::Rasterizer image = page.Rasterize(400, 300);

  // The 100x50 CSS-pixel box paints at 50x25 screen pixels after body zoom.
  const std::size_t inside = (static_cast<std::size_t>(12) * 400 + 20) * 4;
  const std::size_t outside = (static_cast<std::size_t>(40) * 400 + 60) * 4;
  EXPECT_EQ(image.pixels()[inside], 255);
  EXPECT_EQ(image.pixels()[inside + 1], 0);
  EXPECT_EQ(image.pixels()[inside + 2], 0);
  EXPECT_EQ(image.pixels()[outside], 255);
  EXPECT_EQ(image.pixels()[outside + 1], 255);
  EXPECT_EQ(image.pixels()[outside + 2], 255);
}

TEST(PageTest, UserZoomScalesLayoutPaintAndGeometry)
{
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div id=box style=\"background-color:#ff0000;width:100px;height:50px\">"
                    "</div></body>")
          .has_value());
  page.Layout(400, 300);

  dom::Element* box = dom::QuerySelector(*page.document(), "#box");
  ASSERT_NE(box, nullptr);

  // 200%: the same 100x50 CSS-pixel box fills twice as many device pixels.
  EXPECT_FLOAT_EQ(page.SetUserZoom(2.0F), 2.0F);
  paint::Rasterizer image = page.Rasterize(400, 300);
  const std::size_t inside = (static_cast<std::size_t>(40) * 400 + 100) * 4;
  const std::size_t outside = (static_cast<std::size_t>(150) * 400 + 100) * 4;
  EXPECT_EQ(image.pixels()[inside], 255);
  EXPECT_EQ(image.pixels()[inside + 1], 0);
  EXPECT_EQ(image.pixels()[outside], 255);
  EXPECT_EQ(image.pixels()[outside + 1], 255);

  // DOM geometry reports device pixels, so a script sees the zoomed box.
  const auto geometry = page.ElementBoxGeometry(*box);
  ASSERT_TRUE(geometry.has_value());
  EXPECT_NEAR(geometry->width, 200.0F, 1.0F);
  EXPECT_NEAR(geometry->height, 100.0F, 1.0F);

  // Hit-testing takes device pixels and maps them back to CSS pixels: the
  // centre of the zoomed box hits it, a point just past its device-space edge
  // hits an ancestor instead — proof the 2x mapping is applied.
  EXPECT_EQ(
      page.ElementAt(geometry->x + geometry->width / 2.0F, geometry->y + geometry->height / 2.0F),
      box);
  const dom::Element* past_edge =
      page.ElementAt(geometry->x + geometry->width + 4.0F, geometry->y + 4.0F);
  ASSERT_NE(past_edge, nullptr);
  EXPECT_NE(past_edge, box);

  // Content height scales with the zoom (drives the GUI scroll bar).
  const float zoomed_height = page.ContentHeight();
  page.SetUserZoom(1.0F);
  EXPECT_NEAR(page.ContentHeight(), zoomed_height / 2.0F, 1.0F);
}

TEST(PageTest, UserZoomIsClampedAndCombinesWithCssZoom)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"zoom:2;background-color:#ffffff\">"
                            "<div id=box style=\"width:100px;height:10px\"></div></body>")
                  .has_value());
  page.Layout(400, 300);
  dom::Element* box = dom::QuerySelector(*page.document(), "#box");
  ASSERT_NE(box, nullptr);

  // Out-of-range requests clamp instead of distorting the layout.
  EXPECT_FLOAT_EQ(page.SetUserZoom(100.0F), renderer::kMaxUserZoom);
  EXPECT_FLOAT_EQ(page.SetUserZoom(0.0F), renderer::kMinUserZoom);
  // A rejected change is a no-op: no re-layout, same value back.
  EXPECT_FLOAT_EQ(page.SetUserZoom(0.1F), renderer::kMinUserZoom);
  EXPECT_FLOAT_EQ(page.user_zoom(), renderer::kMinUserZoom);

  // CSS zoom (2) and user zoom (0.5) multiply: 100 CSS px -> 100 device px.
  EXPECT_FLOAT_EQ(page.SetUserZoom(0.5F), 0.5F);
  const auto geometry = page.ElementBoxGeometry(*box);
  ASSERT_TRUE(geometry.has_value());
  EXPECT_NEAR(geometry->width, 100.0F, 1.0F);
}

// Find-in-page (Ctrl+F): matching walks the laid-out text runs in document
// order, is ASCII case-insensitive, reports the rectangle of the matched
// characters (not the whole run), and scales with the page zoom.
TEST(PageTest, FindMatchesReportsInRunRectangles)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<p>one two three one</p><p>ONE more</p></body>")
                  .has_value());
  page.Layout(400, 300);

  const auto matches = page.FindMatches("one");
  ASSERT_EQ(matches.size(), 3u);
  for (const FindMatch& match : matches) {
    EXPECT_GT(match.width, 0.0F);
    EXPECT_NEAR(match.height, 16.0F, 0.5F); // the default font size
  }
  // Document order: the second match in the first paragraph sits to the right
  // of the first, the third one is on the next line.
  EXPECT_GT(matches[1].x, matches[0].x);
  EXPECT_GT(matches[2].y, matches[0].y);
  // The rectangle covers the match only: the paragraph runs are wider.
  EXPECT_LT(matches[0].width, matches[1].x - matches[0].x + matches[0].width);

  // The match offset is measured: "three" starts after "one two ".
  const auto three = page.FindMatches("three");
  ASSERT_EQ(three.size(), 1u);
  EXPECT_GT(three[0].x, matches[0].x + matches[0].width);

  // No match / empty query: nothing to report.
  EXPECT_TRUE(page.FindMatches("absent").empty());
  EXPECT_TRUE(page.FindMatches("").empty());

  // Zoomed pages report device pixels for the highlight (browser behavior).
  page.SetUserZoom(2.0F);
  const auto zoomed = page.FindMatches("one");
  ASSERT_EQ(zoomed.size(), 3u);
  EXPECT_NEAR(zoomed[0].x, matches[0].x * 2.0F, 1.0F);
  EXPECT_NEAR(zoomed[0].width, matches[0].width * 2.0F, 1.0F);
}

TEST(PageTest, BodyBackgroundPropagatesToCanvas)
{
  // CSS canvas background: a <body> background paints the whole viewport when
  // <html> has none (e.g. example.com's #f0f0f2 page background).
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ff0000\"><p>x</p></body></html>")
                  .has_value());
  page.Layout(400);
  paint::Rasterizer image = page.Rasterize(400, 300);

  // The bottom-right corner is outside the short body box; it must still be
  // red via background propagation (was white before the fix).
  const std::size_t offset = (static_cast<std::size_t>(290) * 400 + 390) * 4;
  EXPECT_EQ(image.pixels()[offset], 255);
  EXPECT_EQ(image.pixels()[offset + 1], 0);
  EXPECT_EQ(image.pixels()[offset + 2], 0);
}

TEST(PageTest, HtmlBackgroundPaintsCanvas)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html style=\"background-color:#0000ff\"><body><p>x</p></body></html>")
                  .has_value());
  page.Layout(400);
  paint::Rasterizer image = page.Rasterize(400, 300);
  const std::size_t offset = (static_cast<std::size_t>(290) * 400 + 390) * 4;
  EXPECT_EQ(image.pixels()[offset], 0);
  EXPECT_EQ(image.pixels()[offset + 1], 0);
  EXPECT_EQ(image.pixels()[offset + 2], 255);
}

TEST(PageTest, NoBackgroundStaysWhite)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body><p>x</p></body></html>").has_value());
  page.Layout(400);
  paint::Rasterizer image = page.Rasterize(400, 300);
  const std::size_t offset = (static_cast<std::size_t>(290) * 400 + 390) * 4;
  EXPECT_EQ(image.pixels()[offset], 255);
  EXPECT_EQ(image.pixels()[offset + 1], 255);
  EXPECT_EQ(image.pixels()[offset + 2], 255);
}

TEST(PageTest, GifAnimationAdvancesFrames)
{
  Page page;
  // Deterministic frame clock: the assertions below are about the frame
  // schedule, so they must not depend on how long a wall-clock sleep really
  // took on a loaded CI machine.
  double now_ms = 0;
  page.SetAnimationClockForTesting([&now_ms] { return now_ms; });
  ASSERT_TRUE(page.LoadHtml("<body><img id=\"i\" src=\"a.gif\" width=\"1\" height=\"1\"></body>")
                  .has_value());
  page.Layout(400);
  dom::Element* img = dom::QuerySelector(*page.document(), "#i");
  ASSERT_NE(img, nullptr);

  auto animation = std::make_shared<image::GifAnimation>();
  animation->width = 1;
  animation->height = 1;
  animation->loop_count = 0; // loop forever
  image::GifFrame f0;
  f0.rgba = {255, 0, 0, 255}; // red
  f0.delay_cs = 5;            // 50 ms
  image::GifFrame f1;
  f1.rgba = {0, 255, 0, 255}; // green
  f1.delay_cs = 10;           // 100 ms
  animation->frames.push_back(std::move(f0));
  animation->frames.push_back(std::move(f1));

  image::Image first;
  first.width = 1;
  first.height = 1;
  first.rgba = animation->frames[0].rgba;

  const std::uint64_t version = page.layout_version();
  page.SetElementImage(*img, std::move(first), animation);
  EXPECT_NE(page.layout_version(), version);
  const image::Image* current = page.Find(*img);
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->rgba[0], 255); // red first frame

  // Within the first frame's duration nothing changes.
  EXPECT_FALSE(page.AdvanceAnimations());
  current = page.Find(*img);
  EXPECT_EQ(current->rgba[0], 255);

  // At t=120 ms the 50 ms first frame has elapsed and the 100 ms second frame
  // is current: the tick advances to frame 1 (green) and bumps the page
  // version so the UI repaints.
  now_ms = 120;
  const std::uint64_t before = page.layout_version();
  EXPECT_TRUE(page.AdvanceAnimations());
  EXPECT_NE(page.layout_version(), before);
  current = page.Find(*img);
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->rgba[1], 255); // green
}

TEST(PageTest, GifAnimationFiniteLoopStopsOnLastFrame)
{
  Page page;
  double now_ms = 0;
  page.SetAnimationClockForTesting([&now_ms] { return now_ms; });
  ASSERT_TRUE(page.LoadHtml("<body><img id=\"i\" src=\"a.gif\"></body>").has_value());
  dom::Element* img = dom::QuerySelector(*page.document(), "#i");
  ASSERT_NE(img, nullptr);

  auto animation = std::make_shared<image::GifAnimation>();
  animation->width = 1;
  animation->height = 1;
  animation->loop_count = 1; // play exactly once
  image::GifFrame f0;
  f0.rgba = {255, 0, 0, 255};
  f0.delay_cs = 5;
  image::GifFrame f1;
  f1.rgba = {0, 255, 0, 255};
  f1.delay_cs = 5;
  animation->frames.push_back(std::move(f0));
  animation->frames.push_back(std::move(f1));

  image::Image first;
  first.width = 1;
  first.height = 1;
  first.rgba = animation->frames[0].rgba;
  page.SetElementImage(*img, std::move(first), animation);

  // Both 50 ms frames have elapsed: the single allowed pass is over and the
  // animation rests on its last frame.
  now_ms = 150;
  EXPECT_TRUE(page.AdvanceAnimations());
  const image::Image* current = page.Find(*img);
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->rgba[1], 255); // green (last frame)
  EXPECT_FALSE(page.AdvanceAnimations());
}

// A 2x2 solid-color image helper.
image::Image SolidImage(int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
  image::Image img;
  img.width = w;
  img.height = h;
  img.rgba.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4, 255);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const std::size_t o = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(x)) *
                            4;
      img.rgba[o] = r;
      img.rgba[o + 1] = g;
      img.rgba[o + 2] = b;
    }
  }
  return img;
}

TEST(PageTest, FixedAndFlexBoxesPaintDecodedBackgrounds)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml(R"HTML(
    <style>
      body {margin:0;display:flex}
      #wall {position:fixed;top:0;left:0;width:100vw;height:100vh;z-index:-1;
             background-image:url(wall.png);background-repeat:no-repeat}
      #card {width:40px;height:30px;background-image:url(card.png)}
    </style><div id="wall"></div><div id="card"></div>)HTML")
                  .has_value());
  auto* wall = dom::QuerySelector(*page.document(), "#wall");
  auto* card = dom::QuerySelector(*page.document(), "#card");
  ASSERT_NE(wall, nullptr);
  ASSERT_NE(card, nullptr);
  page.SetElementImage(*wall, SolidImage(4, 3, 10, 20, 30));
  page.SetElementImage(*card, SolidImage(2, 2, 70, 80, 90));
  page.Layout(200, 150);
  const auto raster = page.Rasterize(200, 150);
  EXPECT_EQ(raster.pixels()[(100 * 200 + 100) * 4], 10);
  EXPECT_EQ(raster.pixels()[(10 * 200 + 10) * 4], 70);
}

// A 3-frame 2x1 video strip whose frames are solid shades of red.
renderer::Page::VideoStrip MakeTestVideoStrip()
{
  auto frames = std::make_shared<std::vector<image::Image>>();
  for (int i = 0; i < 3; ++i) {
    frames->push_back(SolidImage(2, 1, static_cast<uint8_t>(i * 80), 0, 0));
  }
  renderer::Page::VideoStrip strip;
  strip.frames = std::move(frames);
  strip.frame_rate = 20; // 50 ms per frame
  strip.loop = true;
  return strip;
}

// <video> is a replaced *phrasing* element (HTML spec): it must occupy its
// DOM position in the flow — between the two headings — not jump to the top
// of the document, and the heading that follows must start below it.
TEST(PageTest, VideoKeepsItsDomFlowPosition)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<h2 id=\"a\" style=\"margin:0\">A</h2>"
                            "<video id=\"v\" width=\"320\" height=\"180\"></video>"
                            "<h2 id=\"b\" style=\"margin:0\">B</h2></body>")
                  .has_value());
  dom::Element* a = dom::QuerySelector(*page.document(), "#a");
  dom::Element* v = dom::QuerySelector(*page.document(), "#v");
  dom::Element* b = dom::QuerySelector(*page.document(), "#b");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(v, nullptr);
  ASSERT_NE(b, nullptr);
  page.SetElementVideo(*v, SolidImage(2, 1, 10, 0, 0), MakeTestVideoStrip(), /*autoplay=*/false);
  page.Layout(600, 400);
  const auto ga = page.ElementBoxGeometry(*a);
  const auto gv = page.ElementBoxGeometry(*v);
  const auto gb = page.ElementBoxGeometry(*b);
  ASSERT_TRUE(ga.has_value());
  ASSERT_TRUE(gv.has_value());
  ASSERT_TRUE(gb.has_value());
  EXPECT_NEAR(ga->y, 0.0F, 1.0F);
  EXPECT_NEAR(gv->y, ga->y + ga->height, 2.0F); // directly below heading A
  EXPECT_NEAR(gv->height, 180.0F, 2.0F);
  EXPECT_GE(gb->y, gv->y + gv->height - 2.0F); // heading B below the video
}

// Inline content between two block siblings must render between them (CSS
// 2.1 §9.2.1.1 anonymous blocks), not hoisted above the first block.
TEST(PageTest, InlineTextBetweenBlocksKeepsDomOrder)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<p id=\"a\" style=\"margin:0\">A</p>"
                            "<span id=\"s\">middle</span>"
                            "<p id=\"b\" style=\"margin:0\">B</p></body>")
                  .has_value());
  page.Layout(600, 400);
  dom::Element* a = dom::QuerySelector(*page.document(), "#a");
  dom::Element* s = dom::QuerySelector(*page.document(), "#s");
  dom::Element* b = dom::QuerySelector(*page.document(), "#b");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(s, nullptr);
  ASSERT_NE(b, nullptr);
  const auto ga = page.ElementBoxGeometry(*a);
  const auto gs = page.ElementBoxGeometry(*s);
  const auto gb = page.ElementBoxGeometry(*b);
  ASSERT_TRUE(ga.has_value());
  ASSERT_TRUE(gs.has_value());
  ASSERT_TRUE(gb.has_value());
  EXPECT_NEAR(ga->y, 0.0F, 1.0F);
  EXPECT_GE(gs->y, ga->y + ga->height - 1.0F); // text below first paragraph
  EXPECT_GE(gb->y, gs->y + gs->height - 1.0F); // second paragraph below text
}

TEST(PageTest, VideoAutoplayAdvancesFrames)
{
  Page page;
  double now_ms = 0;
  page.SetAnimationClockForTesting([&now_ms] { return now_ms; });
  ASSERT_TRUE(page.LoadHtml("<body><video id=\"v\" src=\"a.mp4\"></video></body>").has_value());
  page.Layout(400);
  dom::Element* video = dom::QuerySelector(*page.document(), "#v");
  ASSERT_NE(video, nullptr);

  renderer::Page::VideoStrip strip = MakeTestVideoStrip();
  const image::Image& f0 = (*strip.frames)[0];
  page.SetElementVideo(*video, f0, std::move(strip), /*autoplay=*/true);

  const image::Image* current = page.Find(*video);
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->rgba[0], 0); // first frame

  // The first tick starts autoplay at the current frame (no change yet).
  EXPECT_FALSE(page.AdvanceAnimations());
  // After well over one frame duration the next tick advances to frame 2.
  now_ms = 120;
  const std::uint64_t before = page.layout_version();
  EXPECT_TRUE(page.AdvanceAnimations());
  EXPECT_NE(page.layout_version(), before);
  current = page.Find(*video);
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->rgba[0], 160); // frame 2 (2.4 * 20 fps -> frame 2)
}

TEST(PageTest, VideoPlayPauseSeekAndDuration)
{
  Page page;
  double now_ms = 0;
  page.SetAnimationClockForTesting([&now_ms] { return now_ms; });
  ASSERT_TRUE(page.LoadHtml("<body><video id=\"v\" src=\"a.mp4\"></video></body>").has_value());
  page.Layout(400);
  dom::Element* video = dom::QuerySelector(*page.document(), "#v");
  ASSERT_NE(video, nullptr);

  renderer::Page::VideoStrip strip = MakeTestVideoStrip();
  const image::Image& f0 = (*strip.frames)[0];
  page.SetElementVideo(*video, f0, std::move(strip), /*autoplay=*/false);

  EXPECT_FALSE(page.IsVideoPlaying(*video));
  EXPECT_NEAR(page.VideoDuration(*video).value(), 0.15, 0.001); // 3 frames / 20 fps
  EXPECT_NEAR(page.VideoCurrentTime(*video).value(), 0.0, 0.001);

  page.PlayVideo(*video);
  EXPECT_TRUE(page.IsVideoPlaying(*video));
  now_ms = 120;
  page.AdvanceAnimations();
  const image::Image* current = page.Find(*video);
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->rgba[0], 160); // frame 2 while playing

  page.PauseVideo(*video);
  EXPECT_FALSE(page.IsVideoPlaying(*video));
  const double paused_at = page.VideoCurrentTime(*video).value();
  EXPECT_GT(paused_at, 0.1);

  page.SeekVideo(*video, 0.0);
  current = page.Find(*video);
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->rgba[0], 0); // back to the first frame
  EXPECT_NEAR(page.VideoCurrentTime(*video).value(), 0.0, 0.001);

  // Resuming from frame 0 after a seek plays forward again.
  page.PlayVideo(*video);
  EXPECT_TRUE(page.IsVideoPlaying(*video));
}

TEST(PageTest, PaddedInlineImageReservesItsBorderBoxAndPaintsOnlyInsidePadding)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style='margin:0;text-align:center'>"
                            "<img width=40 height=20 style='vertical-align:top;padding:8px 4px;"
                            "margin:3px 2px;border:2px solid #0044cc;background:#cccccc'>"
                            "<div id=next>below</div></body>")
                  .has_value());
  dom::Element* img = dom::QuerySelector(*page.document(), "img");
  dom::Element* next = dom::QuerySelector(*page.document(), "#next");
  ASSERT_NE(img, nullptr);
  ASSERT_NE(next, nullptr);
  page.Layout(100, 100);
  const auto bounds = page.ElementBoxGeometry(*img);
  ASSERT_TRUE(bounds);
  EXPECT_FLOAT_EQ(bounds->x, 24);
  EXPECT_FLOAT_EQ(bounds->y, 3);
  EXPECT_FLOAT_EQ(bounds->width, 52);
  EXPECT_FLOAT_EQ(bounds->height, 40);
  EXPECT_FLOAT_EQ(bounds->client_height, 36);
  const auto following = page.ElementBoxGeometry(*next);
  ASSERT_TRUE(following);
  EXPECT_FLOAT_EQ(following->y, 46);

  page.SetElementImage(*img, SolidImage(4, 2, 192, 64, 0));
  const auto frame = page.Rasterize(100, 100);
  auto red = [&](int x, int y) {
    return frame.pixels()[static_cast<std::size_t>(100 * y + x) * 4];
  };
  EXPECT_EQ(red(50, 1), 255);
  EXPECT_EQ(red(50, 3), 0);
  EXPECT_EQ(red(50, 8), 204);
  EXPECT_EQ(red(50, 13), 192);
  EXPECT_EQ(red(50, 32), 192);
  EXPECT_EQ(red(50, 33), 204);
  EXPECT_EQ(red(28, 18), 204);
  EXPECT_EQ(red(31, 18), 192);
}

TEST(PageTest, RendersElementImageAtIntrinsicSize)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ffffff\"><img></body></html>")
                  .has_value());
  dom::Element* img_el = dom::QuerySelector(*page.document(), "img");
  ASSERT_NE(img_el, nullptr);
  page.SetElementImage(*img_el, SolidImage(2, 2, 255, 0, 0));
  page.Layout(400);
  paint::Rasterizer image = page.Rasterize(400, 100);

  // The 2x2 image sits somewhere on the first line (platform font metrics
  // shift its exact row); its pixels are red.  Scan for the red square instead
  // of hard-coding a row.
  bool found_red = false;
  const std::size_t h = static_cast<std::size_t>(image.height());
  const std::size_t w = static_cast<std::size_t>(image.width());
  for (std::size_t y = 0; y < h && !found_red; ++y) {
    for (std::size_t x = 0; x < w; ++x) {
      const std::size_t p = (y * w + x) * 4;
      if (image.pixels()[p] == 255 && image.pixels()[p + 1] == 0 && image.pixels()[p + 2] == 0) {
        found_red = true;
        break;
      }
    }
  }
  EXPECT_TRUE(found_red);
}

// Scans a rasterized frame for the 2x2 fixture's red corner (SolidImage uses a
// solid colour; this uses a distinct one so text antialiasing cannot match).
bool FrameHasPixels(const paint::Rasterizer& frame, std::uint8_t r, std::uint8_t g, std::uint8_t b)
{
  const std::size_t h = static_cast<std::size_t>(frame.height());
  const std::size_t w = static_cast<std::size_t>(frame.width());
  for (std::size_t y = 0; y < h; ++y) {
    for (std::size_t x = 0; x < w; ++x) {
      const std::size_t p = (y * w + x) * 4;
      if (frame.pixels()[p] == r && frame.pixels()[p + 1] == g && frame.pixels()[p + 2] == b) {
        return true;
      }
    }
  }
  return false;
}

// Block-level and float/flex children that are replaced elements must paint
// their decoded pixels: real site CSS routinely sets `display:block` (covers)
// or puts images in flex rows, and those builders used to lay out a sized but
// empty box (placeholders stayed gray on bilibili's home page).
TEST(PageTest, BlockLevelImagePaintsItsPixels)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ffffff;margin:0\">"
                            "<img id=\"cover\" style=\"display:block;width:40px;height:20px\">"
                            "</body></html>")
                  .has_value());
  dom::Element* img_el = dom::QuerySelector(*page.document(), "#cover");
  ASSERT_NE(img_el, nullptr);
  page.SetElementImage(*img_el, SolidImage(4, 2, 220, 0, 0));
  page.Layout(200);
  const paint::Rasterizer frame = page.Rasterize(200, 100);
  EXPECT_TRUE(FrameHasPixels(frame, 220, 0, 0));
}

TEST(PageTest, FlexItemImagePaintsItsPixels)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ffffff;margin:0\">"
                            "<div style=\"display:flex\">"
                            "<img id=\"cover\" style=\"width:40px;height:20px\">"
                            "</div></body></html>")
                  .has_value());
  dom::Element* img_el = dom::QuerySelector(*page.document(), "#cover");
  ASSERT_NE(img_el, nullptr);
  page.SetElementImage(*img_el, SolidImage(4, 2, 0, 220, 0));
  page.Layout(200);
  const paint::Rasterizer frame = page.Rasterize(200, 100);
  EXPECT_TRUE(FrameHasPixels(frame, 0, 220, 0));
}

TEST(PageTest, FloatedImagePaintsItsPixels)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ffffff;margin:0\">"
                            "<img id=\"avatar\" style=\"float:left;width:40px;height:20px\">"
                            "<p>text beside the float</p></body></html>")
                  .has_value());
  dom::Element* img_el = dom::QuerySelector(*page.document(), "#avatar");
  ASSERT_NE(img_el, nullptr);
  page.SetElementImage(*img_el, SolidImage(4, 2, 0, 0, 220));
  page.Layout(200);
  const paint::Rasterizer frame = page.Rasterize(200, 100);
  EXPECT_TRUE(FrameHasPixels(frame, 0, 0, 220));
}

// Late image attaches (lazy loading) for size-stable elements must not
// rebuild the layout tree: real pages load hundreds of covers that way and a
// full relayout per image (measured ~600 ms on bilibili) froze scrolling.
// The painter picks the attached pixels up in place.
TEST(PageTest, LateImageAttachKeepsLayoutWhenSizeIsDefinite)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\">"
                            "<img id=\"a\" style=\"display:block;width:40px;height:20px\">"
                            "</body>")
                  .has_value());
  dom::Element* a = dom::QuerySelector(*page.document(), "#a");
  ASSERT_NE(a, nullptr);
  page.Layout(200, 100);
  ASSERT_TRUE(page.HasLayout());
  page.SetElementImages({a}, SolidImage(4, 2, 0, 200, 0));
  EXPECT_TRUE(page.HasLayout()) << "a size-stable attach must not invalidate layout";
  const paint::Rasterizer frame = page.Rasterize(200, 100);
  EXPECT_TRUE(FrameHasPixels(frame, 0, 200, 0));
}

// Without a definite size the replaced box follows the intrinsic dimensions:
// that attach must invalidate the layout tree.
TEST(PageTest, LateImageAttachRelayoutsIntrinsicSizedBoxes)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body style=\"margin:0\"><img id=\"a\"></body>").has_value());
  dom::Element* a = dom::QuerySelector(*page.document(), "#a");
  ASSERT_NE(a, nullptr);
  page.Layout(200, 100);
  ASSERT_TRUE(page.HasLayout());
  page.SetElementImage(*a, SolidImage(6, 3, 200, 0, 0));
  EXPECT_FALSE(page.HasLayout()) << "an intrinsic-sized attach must invalidate layout";
  page.Layout(200, 100);
  const paint::Rasterizer frame = page.Rasterize(200, 100);
  EXPECT_TRUE(FrameHasPixels(frame, 200, 0, 0));
}

TEST(PageTest, CanvasFillRectRendersBackingStore)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ffffff\"><canvas></canvas>"
                            "</body></html>")
                  .has_value());
  dom::Element* canvas = dom::QuerySelector(*page.document(), "canvas");
  ASSERT_NE(canvas, nullptr);

  page.FillCanvasRect(*canvas, 2, 3, 8, 6, {255, 0, 0, 255});
  page.FillCanvasRect(*canvas, 4, 4, 2, 2, {0, 0, 255, 128});

  const image::Image* backing_store = page.Find(*canvas);
  ASSERT_NE(backing_store, nullptr);
  EXPECT_EQ(backing_store->width, 300);
  EXPECT_EQ(backing_store->height, 150);

  page.Layout(400);
  const paint::Rasterizer image = page.Rasterize(400, 200);
  const auto pixel = [&image](int x, int y) {
    const std::size_t offset =
        (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width()) +
         static_cast<std::size_t>(x)) *
        4;
    return css::Color{image.pixels()[offset],
                      image.pixels()[offset + 1],
                      image.pixels()[offset + 2],
                      image.pixels()[offset + 3]};
  };
  EXPECT_EQ(pixel(8, 8), (css::Color{255, 255, 255, 255}));
  EXPECT_EQ(pixel(11, 12), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(pixel(13, 13), (css::Color{127, 0, 128, 255}));
}

TEST(PageTest, LoadHtmlClearsStaleElementImages)
{
  // Image entries are keyed by element address.  After a navigation the old
  // DOM (and its element addresses) is gone; a stale entry could be reused by
  // a new element at the same address and render the previous page's image.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body><img></body></html>").has_value());
  dom::Element* img_el = dom::QuerySelector(*page.document(), "img");
  ASSERT_NE(img_el, nullptr);
  page.SetElementImage(*img_el, SolidImage(2, 2, 255, 0, 0));

  // Navigate: the previous document (and img element) is replaced.
  ASSERT_TRUE(page.LoadHtml("<html><body><p>x</p></body></html>").has_value());
  page.Layout(400);
  paint::Rasterizer image = page.Rasterize(400, 100);
  // No red image pixels may survive the navigation (the new page has no img).
  bool saw_red = false;
  const auto& pix = image.pixels();
  for (std::size_t i = 0; i + 2 < pix.size(); i += 4) {
    if (pix[i] == 255 && pix[i + 1] == 0 && pix[i + 2] == 0) {
      saw_red = true;
      break;
    }
  }
  EXPECT_FALSE(saw_red);
}

TEST(PageTest, ImageWithExplicitWidthScalesAndFills)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ffffff\">"
                            "<img style=\"width: 100px\"></body></html>")
                  .has_value());
  dom::Element* img_el = dom::QuerySelector(*page.document(), "img");
  ASSERT_NE(img_el, nullptr);
  // 2x4 image: explicit width 100px -> height 200px (aspect ratio kept).
  page.SetElementImage(*img_el, SolidImage(2, 4, 0, 0, 255));
  page.Layout(400);
  paint::Rasterizer image = page.Rasterize(400, 300);

  // Content box spans (8,8)-(108,208); a pixel near its center is blue.
  const std::size_t o = (static_cast<std::size_t>(100) * 400 + 60) * 4;
  EXPECT_EQ(image.pixels()[o], 0);
  EXPECT_EQ(image.pixels()[o + 1], 0);
  EXPECT_EQ(image.pixels()[o + 2], 255);
}

TEST(PageTest, ConcurrentRasterizeAndImageInjection)
{
  // Regression: the GUI paints on the main thread while the worker thread
  // injects decoded images (SetElementImage + Layout).  Page must serialize
  // these; without the mutex the rasterizer reads a destroyed image entry and
  // crashes in DrawImage.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body style=\"background-color:#ffffff\">"
                            "<img><img><img><p>text</p></body></html>")
                  .has_value());
  std::vector<dom::Element*> imgs;
  std::vector<dom::Node*> stack;
  for (dom::Node* child : page.document()->ChildNodes()) {
    stack.push_back(child);
  }
  while (!stack.empty()) {
    dom::Node* node = stack.back();
    stack.pop_back();
    if (node->node_type() == dom::NodeType::kElement) {
      auto* el = static_cast<dom::Element*>(node);
      if (el->tag_name() == "img") {
        imgs.push_back(el);
      }
      for (dom::Node* child : node->ChildNodes()) {
        stack.push_back(child);
      }
    }
  }
  ASSERT_GE(imgs.size(), 2u);
  page.Layout(400);

  std::atomic<bool> stop{false};
  std::thread writer([&] {
    int i = 0;
    while (!stop) {
      page.SetElementImage(*imgs[static_cast<std::size_t>(i) % imgs.size()],
                           SolidImage(4, 4, 200, 100, 50));
      page.Layout(400);
      ++i;
    }
  });

  for (int k = 0; k < 200; ++k) {
    paint::Rasterizer raster = page.Rasterize(400, 200);
    EXPECT_EQ(raster.width(), 400);
    page.ContentHeight();
    page.ElementAt(10.0f, 10.0f);
  }

  stop = true;
  writer.join();
}

TEST(PageTest, ContentHeight)
{
  Page page;
  EXPECT_EQ(page.ContentHeight(), 0.0f); // no layout yet

  ASSERT_TRUE(page.LoadHtml("<body><div style=\"height:500px\">x</div></body>").has_value());
  EXPECT_EQ(page.ContentHeight(), 0.0f); // loaded but not laid out yet

  page.Layout(400);
  // body default margin (8px top + 8px bottom) plus the 500px div.
  EXPECT_FLOAT_EQ(page.ContentHeight(), 516.0f);
}

TEST(PageTest, RasterizeScrollsContent)
{
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div style=\"background-color:#ff0000;width:100px;height:50px\">x</div>"
                    "</body>")
          .has_value());
  page.Layout(400);

  const auto pixel = [](const paint::Rasterizer& image, int x, int y) {
    const std::size_t offset =
        (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width()) +
         static_cast<std::size_t>(x)) *
        4;
    return css::Color{image.pixels()[offset],
                      image.pixels()[offset + 1],
                      image.pixels()[offset + 2],
                      image.pixels()[offset + 3]};
  };

  const paint::Rasterizer top = page.Rasterize(400, 300, 0);
  const paint::Rasterizer scrolled = page.Rasterize(400, 300, 20);

  // The red div spans y=8..58 at offset 0; at offset 20 it moves up to y=0..38.
  EXPECT_EQ(pixel(top, 50, 20), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(pixel(scrolled, 50, 20), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(pixel(top, 50, 50), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(pixel(scrolled, 50, 50), (css::Color{255, 255, 255, 255}));
  EXPECT_EQ(pixel(top, 50, 0), (css::Color{255, 255, 255, 255}));
  EXPECT_EQ(pixel(scrolled, 50, 0), (css::Color{255, 0, 0, 255}));
}

TEST(PageTest, LoadMissingFile)
{
  Page page;
  const auto result = page.LoadFile("/nonexistent/neko_missing_file.html");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kIo);
}

TEST(PageTest, ElementAtHitTestsInlineContent)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><p>plain <a href=\"https://example.com/x\">link</a></p></body>")
                  .has_value());
  page.Layout(400);

  dom::Element* link = dom::QuerySelector(*page.document(), "a");
  dom::Element* p = dom::QuerySelector(*page.document(), "p");
  ASSERT_NE(link, nullptr);
  ASSERT_NE(p, nullptr);

  // Click the center of each text run and check which element is hit.
  const dom::Element* hit_link = nullptr;
  const dom::Element* hit_plain = nullptr;
  std::function<void(const layout::LayoutBox&)> walk = [&](const layout::LayoutBox& box) {
    for (const layout::Line& line : box.lines) {
      for (const layout::TextRun& run : line.runs) {
        // Use the run's measured width (real font advances when available).
        const float cx = run.x + run.width / 2.0f;
        const float cy = run.y + run.font_size / 2.0f;
        const dom::Element* hit = page.ElementAt(cx, cy);
        if (run.element == link && run.text == "link") {
          hit_link = hit;
        } else if (run.element == p && run.text == "plain") {
          hit_plain = hit;
        }
      }
    }
    for (const auto& child : box.children) {
      walk(*child);
    }
  };
  walk(*page.layout_root());

  ASSERT_NE(hit_link, nullptr);
  EXPECT_EQ(hit_link, static_cast<const dom::Element*>(link));
  ASSERT_NE(hit_plain, nullptr);
  EXPECT_EQ(hit_plain, static_cast<const dom::Element*>(p));
}

TEST(PageTest, ElementAtOutsideContentReturnsNull)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><p>hi</p></body>").has_value());
  page.Layout(400);
  // Far below the laid-out content (and outside the root box) -> no element.
  EXPECT_EQ(page.ElementAt(10.0f, 100000.0f), nullptr);

  // No layout tree yet -> nullptr regardless of the point.
  Page empty;
  ASSERT_TRUE(empty.LoadHtml("<body><p>hi</p></body>").has_value());
  EXPECT_EQ(empty.ElementAt(10.0f, 20.0f), nullptr);
}

TEST(PageTest, LoadFile)
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "neko_renderer_test";
  fs::create_directories(dir);
  const fs::path file = dir / "page.html";
  {
    std::ofstream out(file);
    out << "<body><p>from file</p></body>";
  }
  Page page;
  const auto result = page.LoadFile(file.string());
  ASSERT_TRUE(result.has_value());
  EXPECT_NE(page.DumpDom().find("from file"), std::string::npos);
  fs::remove_all(dir);
}

// --- button / appearance rendering ---------------------------------------

// Reads the RGB triple at (x, y) of a 400x300 raster.
std::tuple<int, int, int> RgbAt(const paint::Rasterizer& image, int x, int y)
{
  const std::size_t offset = (static_cast<std::size_t>(y) * 400 + static_cast<std::size_t>(x)) * 4;
  return {image.pixels()[offset], image.pixels()[offset + 1], image.pixels()[offset + 2]};
}

TEST(PageTest, BackgroundPositionSelectsTheRequestedRowsAndRepeatsOnOneAxis)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml(R"HTML(
    <style>body{margin:0}
      div{width:16px;height:4px;background:url(sprite.png) 0 -2px repeat-x}
      #next{background-position:-20001px 1px}
    </style><div id="first"></div><div id="next"></div>)HTML")
                  .has_value());
  for (const auto* selector : {"#first", "#next"}) {
    auto* div = dom::QuerySelector(*page.document(), selector);
    ASSERT_NE(div, nullptr);
    auto tile = SolidImage(2, 4, 240, 10, 10);
    for (std::size_t i = 0; i < 8; ++i) {
      tile.rgba[i * 4] = i < 4 ? 240 : 0;
      tile.rgba[i * 4 + 2] = i % 2 == 0 ? 10 : 210;
    }
    page.SetElementImage(*div, std::move(tile));
  }
  page.Layout(400, 300);
  const auto image = page.Rasterize(400, 300);
  EXPECT_EQ(RgbAt(image, 0, 0), std::make_tuple(0, 10, 10));
  EXPECT_EQ(RgbAt(image, 15, 1), std::make_tuple(0, 10, 210));
  EXPECT_EQ(RgbAt(image, 5, 2), std::make_tuple(255, 255, 255));
  EXPECT_EQ(RgbAt(image, 5, 4), std::make_tuple(255, 255, 255));
  EXPECT_EQ(RgbAt(image, 0, 5), std::make_tuple(240, 10, 210));
  EXPECT_EQ(RgbAt(image, 15, 7), std::make_tuple(0, 10, 10));
  EXPECT_EQ(RgbAt(image, 15, 8), std::make_tuple(255, 255, 255));
}

bool HasColor(const paint::Rasterizer& image, int r, int g, int b)
{
  for (std::size_t i = 0; i + 2 < image.pixels().size(); i += 4) {
    if (image.pixels()[i] == r && image.pixels()[i + 1] == g && image.pixels()[i + 2] == b) {
      return true;
    }
  }
  return false;
}

TEST(PageTest, ButtonRendersNativeAppearance)
{
  // A <button> defaults to appearance:auto (WHATWG rendering §15.5.4) and
  // paints a native buttonface with an outset border.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><button>OK</button></body>").has_value());
  page.Layout(400);
  const paint::Rasterizer image = page.Rasterize(400, 300);
  // Button box starts at (8,8) (body margin); (12,12) is inside the 2px
  // border, in the left padding — buttonface, no glyph there.
  EXPECT_EQ((RgbAt(image, 12, 12)), (std::make_tuple(0xec, 0xec, 0xec)));
  EXPECT_TRUE(HasColor(image, 0xec, 0xec, 0xec));
}

TEST(PageTest, ButtonAppearanceNoneDisablesNativeLook)
{
  // appearance:none drops the native face; the UA border (black) remains.
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body><button style=\"appearance: none\">OK</button></body>").has_value());
  page.Layout(400);
  const paint::Rasterizer image = page.Rasterize(400, 300);
  EXPECT_FALSE(HasColor(image, 0xec, 0xec, 0xec));
  // Top-left corner of the button box: the 2px UA border is black.
  EXPECT_EQ((RgbAt(image, 8, 8)), (std::make_tuple(0, 0, 0)));
}

TEST(PageTest, ButtonAutoUsesAuthorBackground)
{
  // With a definite appearance (button, auto) author background-color still
  // wins over the native face (browser behavior for e.g. styled dropdown
  // buttons); the native buttonface is only the no-style fallback.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><button style=\"background-color:#ff0000;"
                            "width:100px;height:30px\">B</button></body>")
                  .has_value());
  page.Layout(400);
  const paint::Rasterizer image = page.Rasterize(400, 300);
  EXPECT_EQ((RgbAt(image, 20, 15)), (std::make_tuple(255, 0, 0)));
  EXPECT_FALSE(HasColor(image, 0xec, 0xec, 0xec));
}

TEST(PageTest, ButtonNoneUsesAuthorBackground)
{
  // appearance:none -> plain CSS box: the author's background paints.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><button style=\"appearance:none;background-color:#ff0000;"
                            "width:100px;height:30px\">B</button></body>")
                  .has_value());
  page.Layout(400);
  const paint::Rasterizer image = page.Rasterize(400, 300);
  EXPECT_EQ((RgbAt(image, 20, 15)), (std::make_tuple(255, 0, 0)));
}

TEST(PageTest, AppearanceButtonForcesNativeLookOnDiv)
{
  // appearance:button forces the button look on any element.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><div style=\"appearance:button;width:80px;height:30px\">"
                            "D</div></body>")
                  .has_value());
  page.Layout(400);
  const paint::Rasterizer image = page.Rasterize(400, 300);
  // The button face must be painted somewhere in the box.  Assert by color
  // presence rather than an exact pixel: font metrics vary across platforms
  // and can shift the glyph over a fixed sample coordinate.
  EXPECT_TRUE(HasColor(image, 0xec, 0xec, 0xec));
}

TEST(PageTest, FloatPaintsAboveBlockChildBackground)
{
  // A float paints above in-flow block children but below inline content
  // (CSS2.1 Appendix E).  A red float followed by a block element with a
  // background must not be covered by that background where they overlap.
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><div style=\"width:300px\">"
                            "<span style=\"float:left;background:red;width:100px;height:50px\">"
                            "L</span>"
                            "<p style=\"background:gray\">after</p>"
                            "</div></body>")
                  .has_value());
  page.Layout(400);
  const paint::Rasterizer image = page.Rasterize(400, 300);
  // The following paragraph's gray background box (y~24..43, full width)
  // overlaps the red float (y 8..58, x<100).  In the overlap the float must
  // win: the pixel must stay red, not gray.
  EXPECT_EQ((RgbAt(image, 20, 30)), (std::make_tuple(255, 0, 0)));
  EXPECT_EQ((RgbAt(image, 20, 40)), (std::make_tuple(255, 0, 0)));
}

// ---------------------------------------------------------------------------
// Character encoding + renderer performance
// ---------------------------------------------------------------------------

TEST(PageTest, LoadHtmlTranscodesGbkDocument)
{
  // A GBK document whose <meta charset=gb2312> declaration must trigger the
  // transcoder before the tokenizer runs.  The title text "中文" is GBK bytes
  // 0xD6D0 0xCEC4.
  const std::string gbk = "<html><head><meta charset=\"gb2312\">"
                          "<title>\xD6\xD0\xCE\xC4</title></head>"
                          "<body><p>\xD6\xD0\xCE\xC4\xD1\xA7\xCF\xB0</p></body></html>";
  Page page;
  ASSERT_TRUE(page.LoadHtml(gbk).has_value());
  EXPECT_EQ(page.document()->Title(), "\xE4\xB8\xAD\xE6\x96\x87"); // 中文
  EXPECT_NE(page.DumpDom().find("\xE4\xB8\xAD\xE6\x96\x87\xE5\xAD\xA6\xE4\xB9\xA0"),
            std::string::npos);
}

TEST(PageTest, HttpCharsetHintUsedForGbkBody)
{
  // No <meta> declaration: the HTTP charset hint must drive the decode.
  const std::string gbk = "<html><head><title>\xD6\xD0\xCE\xC4</title></head><body>x</body></html>";
  Page page;
  ASSERT_TRUE(page.LoadHtml(gbk, base::encoding::Charset::kGb18030).has_value());
  EXPECT_EQ(page.document()->Title(), "\xE4\xB8\xAD\xE6\x96\x87");
}

TEST(PageTest, Utf8BomOverridesHint)
{
  // A UTF-8 BOM is more authoritative than the HTTP hint.
  const std::string doc = "\xEF\xBB\xBF<html><head><title>ok</title></head></html>";
  Page page;
  ASSERT_TRUE(page.LoadHtml(doc, base::encoding::Charset::kGb18030).has_value());
  EXPECT_EQ(page.document()->Title(), "ok");
}

TEST(PageTest, LayoutVersionTracksContentMutations)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><p>hi</p></body>").has_value());
  const std::uint64_t v0 = page.layout_version();
  page.Layout(400);
  const std::uint64_t v1 = page.layout_version();
  EXPECT_GT(v1, v0);
  page.ReapplyStyles();
  EXPECT_GT(page.layout_version(), v1);
  // Rasterizing does not change the version (display list cache is stable).
  const std::uint64_t v2 = page.layout_version();
  (void)page.Rasterize(400, 300);
  EXPECT_EQ(page.layout_version(), v2);
}

TEST(PageTest, ExternalStylesheetUpdateBuildsLayoutImmediately)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><div id=\"target\">content</div></body>").has_value());
  dom::Element* target = dom::QuerySelector(*page.document(), "#target");
  ASSERT_NE(target, nullptr);
  EXPECT_FALSE(page.HasLayout());

  page.SetExternalStylesheets(
      {css::ParseStyleSheet("#target { width: 240px; height: 30px; background-color: #ff0000; }")});

  ASSERT_TRUE(page.HasLayout());
  const auto geometry = page.ElementBoxGeometry(*target);
  ASSERT_TRUE(geometry.has_value());
  EXPECT_FLOAT_EQ(geometry->width, 240.0f);
  EXPECT_FLOAT_EQ(geometry->height, 30.0f);
}

TEST(PageTest, RasterizeIntoClearsBackgroundWithoutLayout)
{
  // The banded screenshot path rasterizes through RasterizeInto() without
  // requiring a layout tree first: an empty document must still produce the
  // canvas background, exactly like a full-page Rasterize() would.
  Page page;
  paint::Rasterizer band(16, 8);
  band.Clear(css::Color{0, 0, 0, 255}); // dirty buffer, must be overwritten
  page.RasterizeInto(band, 0, 8, 0.0f);
  for (int y = 0; y < 8; ++y) {
    for (int x = 0; x < 16; ++x) {
      const std::size_t offset =
          (static_cast<std::size_t>(y) * 16 + static_cast<std::size_t>(x)) * 4;
      EXPECT_EQ(band.pixels()[offset + 0], 255);
      EXPECT_EQ(band.pixels()[offset + 1], 255);
      EXPECT_EQ(band.pixels()[offset + 2], 255);
      EXPECT_EQ(band.pixels()[offset + 3], 255);
    }
  }
}

TEST(PageTest, BandedRasterizeMatchesFullRasterization)
{
  // The CLI screenshot path rasterizes tall pages band by band through
  // RasterizeInto() to keep peak memory within one band.  The stitched bands
  // must be pixel-identical to one full-page rasterization.
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div style=\"background-color:#ff0000;width:300px;height:150px\">a</div>"
                    "<div style=\"background-color:#00ff00;width:300px;height:150px\">b</div>"
                    "<div style=\"background-color:#0000ff;width:300px;height:150px\">c</div>"
                    "</body>")
          .has_value());
  page.Layout(400);

  constexpr int kWidth = 400;
  constexpr int kHeight = 430; // spans more than two 128-row bands
  constexpr int kBandHeight = 128;

  const paint::Rasterizer full = page.Rasterize(kWidth, kHeight);
  paint::Rasterizer band(kWidth, kBandHeight);
  const auto width = static_cast<std::size_t>(kWidth);
  const std::size_t row_bytes = width * 4;
  std::vector<std::uint8_t> stitched(static_cast<std::size_t>(kHeight) * row_bytes);
  const auto pixel_at = [](const paint::Rasterizer& raster, std::size_t x, std::size_t y) {
    const std::size_t offset = (y * static_cast<std::size_t>(raster.width()) + x) * 4;
    return std::array<std::uint8_t, 4>{raster.pixels()[offset],
                                       raster.pixels()[offset + 1],
                                       raster.pixels()[offset + 2],
                                       raster.pixels()[offset + 3]};
  };
  for (int y0 = 0; y0 < kHeight; y0 += kBandHeight) {
    const int rows = std::min(kBandHeight, kHeight - y0);
    page.RasterizeInto(band, 0, rows, static_cast<float>(y0));
    for (std::size_t y = 0; y < static_cast<std::size_t>(rows); ++y) {
      for (std::size_t x = 0; x < width; ++x) {
        const auto band_pixel = pixel_at(band, x, y);
        const auto full_pixel = pixel_at(full, x, static_cast<std::size_t>(y0) + y);
        if (band_pixel != full_pixel) {
          FAIL() << "band y0=" << y0 << " pixel (" << x << ", " << static_cast<std::size_t>(y0) + y
                 << "): band=(" << static_cast<int>(band_pixel[0]) << ","
                 << static_cast<int>(band_pixel[1]) << "," << static_cast<int>(band_pixel[2]) << ","
                 << static_cast<int>(band_pixel[3]) << ") full=(" << static_cast<int>(full_pixel[0])
                 << "," << static_cast<int>(full_pixel[1]) << "," << static_cast<int>(full_pixel[2])
                 << "," << static_cast<int>(full_pixel[3]) << ")";
        }
      }
    }
    std::copy_n(band.pixels().begin(),
                static_cast<std::size_t>(rows) * row_bytes,
                // The iterator offset must be the signed difference_type: a
                // std::size_t operand trips clang -Wsign-conversion at the
                // operator+ call.  GCC does not diagnose the conversion through
                // the libstdc++ system header, which is why the earlier
                // GCC-only re-check missed it.
                stitched.begin() +
                    static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y0) * row_bytes));
  }
  EXPECT_EQ(stitched, full.pixels());
}

TEST(PageTest, ParallelBandedRasterizeMatchesSerial)
{
  // The banded screenshot path rasterizes each band in parallel sub-bands on
  // a thread pool; the band content must stay byte-identical to the serial
  // band rasterization.  The trailing partial band (rows < band height) is
  // the interesting case: the visible band must be intersected into every
  // worker band, otherwise rows beyond it would be drawn.
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div style=\"background-color:#ff0000;width:300px;height:150px\">a</div>"
                    "<div style=\"background-color:#00ff00;width:300px;height:150px\">b</div>"
                    "<div style=\"background-color:#0000ff;width:300px;height:150px\">c</div>"
                    "</body>")
          .has_value());
  page.Layout(400);

  constexpr int kWidth = 400;
  constexpr int kHeight = 430; // 128-row bands with a 46-row trailing band
  constexpr int kBandHeight = 128;

  base::ThreadPool pool(4);
  paint::Rasterizer serial(kWidth, kBandHeight);
  paint::Rasterizer parallel(kWidth, kBandHeight);
  const auto row_bytes = static_cast<std::ptrdiff_t>(kWidth) * 4;
  for (int y0 = 0; y0 < kHeight; y0 += kBandHeight) {
    const int rows = std::min(kBandHeight, kHeight - y0);
    const auto band_bytes = static_cast<std::ptrdiff_t>(rows) * row_bytes;
    page.RasterizeInto(serial, 0, rows, static_cast<float>(y0));
    page.RasterizeInto(parallel, 0, rows, static_cast<float>(y0), &pool);
    const std::vector<std::uint8_t> serial_band(serial.pixels().begin(),
                                                serial.pixels().begin() + band_bytes);
    const std::vector<std::uint8_t> parallel_band(parallel.pixels().begin(),
                                                  parallel.pixels().begin() + band_bytes);
    EXPECT_EQ(serial_band, parallel_band) << "band y0=" << y0 << " rows=" << rows;
  }
}

TEST(PageTest, ScrollBlitBandMatchesFullRasterization)
{
  // The UI scroll-blit path must reproduce the full rasterization at the new
  // scroll offset: shift the cached buffer, then re-rasterize only the exposed
  // band (RasterizeInto), and compare against a from-scratch rasterize.
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div style=\"background-color:#ff0000;width:300px;height:60px\">a</div>"
                    "<div style=\"background-color:#00ff00;width:300px;height:80px\">b</div>"
                    "<div style=\"background-color:#0000ff;width:300px;height:60px\">c</div>"
                    "</body>")
          .has_value());
  page.Layout(400);

  constexpr int kWidth = 400;
  constexpr int kHeight = 300;
  const int from = 30;
  const int to = 110; // scroll down by 80px

  const paint::Rasterizer full_old = page.Rasterize(kWidth, kHeight, static_cast<float>(from));
  EXPECT_TRUE(page.CanScrollBlit(page.layout_version()));
  paint::Rasterizer blit = full_old; // cached buffer at scroll=from
  const int delta = from - to;       // negative: content moves up
  blit.ShiftRows(delta);
  const int band_y0 = kHeight + delta;
  const int band_y1 = kHeight;
  page.RasterizeInto(blit, band_y0, band_y1, static_cast<float>(to));

  const paint::Rasterizer full_new = page.Rasterize(kWidth, kHeight, static_cast<float>(to));
  ASSERT_EQ(blit.pixels().size(), full_new.pixels().size());
  EXPECT_EQ(blit.pixels(), full_new.pixels());
}

TEST(PageTest, ScrollUpBlitBandMatchesFullRasterization)
{
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div style=\"background-color:#ff0000;width:300px;height:60px\">a</div>"
                    "<div style=\"background-color:#00ff00;width:300px;height:80px\">b</div>"
                    "<div style=\"background-color:#0000ff;width:300px;height:60px\">c</div>"
                    "</body>")
          .has_value());
  page.Layout(400);

  constexpr int kWidth = 400;
  constexpr int kHeight = 300;
  const int from = 110;
  const int to = 30; // scroll up by 80px

  const paint::Rasterizer full_old = page.Rasterize(kWidth, kHeight, static_cast<float>(from));
  paint::Rasterizer blit = full_old;
  const int delta = from - to; // positive: content moves down
  blit.ShiftRows(delta);
  page.RasterizeInto(blit, 0, delta, static_cast<float>(to));

  const paint::Rasterizer full_new = page.Rasterize(kWidth, kHeight, static_cast<float>(to));
  EXPECT_EQ(blit.pixels(), full_new.pixels());
}

TEST(PageTest, RasterizeFullReusesBuffer)
{
  Page page;
  ASSERT_TRUE(
      page.LoadHtml("<body style=\"background-color:#ffffff\">"
                    "<div style=\"background-color:#ff0000;width:100px;height:40px\">x</div>"
                    "</body>")
          .has_value());
  page.Layout(400);
  paint::Rasterizer raster(400, 300);
  page.RasterizeFull(raster, 0.0f, nullptr);
  const std::size_t offset = (static_cast<std::size_t>(20) * 400 + 50) * 4;
  EXPECT_EQ(raster.pixels()[offset], 255);
  EXPECT_EQ(raster.pixels()[offset + 1], 0);
}

// Attaching one decoded image to several elements copies the pixels for each
// target, except the last, which takes ownership (the rvalue overload).  The
// copy is what made a shared cover cost N times its RGBA size, and a single
// element (the common case) paid one extra copy that lived until the caller's
// batch loop ended.
TEST(PageTest, SetElementImagesMovesThePixelsIntoTheLastTarget)
{
  renderer::Page page;
  ASSERT_TRUE(page.LoadHtml("<html><body>"
                            "<img id=\"a\" width=\"2\" height=\"2\">"
                            "<img id=\"b\" width=\"2\" height=\"2\">"
                            "</body></html>")
                  .has_value());
  auto* doc = page.document();
  dom::Element* a = dom::QuerySelector(*doc, "#a");
  dom::Element* b = dom::QuerySelector(*doc, "#b");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);

  image::Image source;
  source.width = 2;
  source.height = 2;
  source.rgba.assign(2 * 2 * 4, 0x80);
  page.SetElementImagesMoving({a, b}, std::move(source), nullptr);

  // The library moved the buffer instead of copying it for the last target.
  EXPECT_TRUE(source.rgba.empty());
  const image::Image* first = page.Find(*a);
  const image::Image* last = page.Find(*b);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(first->width, 2);
  EXPECT_EQ(last->width, 2);
  EXPECT_EQ(last->rgba.size(), 4u * 4u);
}

TEST(PageTest, HoverStateRestylesAndKeepsLayout)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><style>a:hover { color: red; }</style>"
                            "<a href=\"https://example.com/\">x</a></body>")
                  .has_value());
  page.Layout(400);
  ASSERT_NE(page.layout_root(), nullptr);
  const std::uint64_t before = page.layout_version();

  dom::Element* a = dom::QuerySelector(*page.document(), "a");
  ASSERT_NE(a, nullptr);
  page.SetHoveredElement(a);

  // Setting the hovered element re-runs the cascade and rebuilds the layout in
  // place: the version is bumped, but the layout tree stays valid.  A null
  // root here would make the UI's Refresh() treat the page as freshly loaded
  // and reset the scroll position to the top.
  EXPECT_GT(page.layout_version(), before);
  EXPECT_NE(page.layout_root(), nullptr);

  // Clearing the hover state also keeps the layout valid.
  const std::uint64_t after = page.layout_version();
  page.SetHoveredElement(nullptr);
  EXPECT_GT(page.layout_version(), after);
  EXPECT_NE(page.layout_root(), nullptr);
}

// Regression: when a script removes the hovered element from the DOM (the
// document pointer stays the same, so the UI's hover cache is not reset), the
// stale :hover pointer must not be dereferenced during the next cascade pass.
// This would be a use-after-free in IsSelfOrAncestor while matching :hover.
TEST(PageTest, HoveredElementRemovedFromDomDoesNotDangle)
{
  Page page;
  ASSERT_TRUE(page.LoadHtml("<body><style>*:hover { color: red; }</style>"
                            "<a id=\"x\" href=\"https://example.com/\">x</a></body>")
                  .has_value());
  page.Layout(400);

  dom::Element* a = dom::QuerySelector(*page.document(), "a");
  ASSERT_NE(a, nullptr);
  page.SetHoveredElement(a); // Page stores the pointer as hovered

  // A script replaces the body's content, destroying the hovered <a>.
  dom::Element* body = dom::QuerySelector(*page.document(), "body");
  ASSERT_NE(body, nullptr);
  while (body->first_child() != nullptr) {
    body->RemoveChild(body->first_child());
  }

  // The cascade must drop the dangling hovered pointer instead of matching
  // :hover against freed memory (no crash under ASan).
  EXPECT_NO_FATAL_FAILURE(page.ReapplyStyles());
  // The page stays usable: ReapplyStyles rebuilds a fresh (now empty) layout
  // tree rather than leaving the root null.
  EXPECT_NE(page.layout_root(), nullptr);
}

TEST(PageTest, ScrollBlitMatchesFullRasterize)
{
  Page page;
  std::string html = "<body style=\"background:#ffffff\">";
  for (int i = 0; i < 120; ++i) {
    html += "<p style=\"font-size:16px\">The quick brown fox jumps " + std::to_string(i) + "</p>";
  }
  html += "</body>";
  ASSERT_TRUE(page.LoadHtml(html).has_value());
  page.Layout(400);

  const int w = 400;
  const int h = 300;
  const auto count_diff = [](const paint::Rasterizer& a, const paint::Rasterizer& b) {
    int diff = 0;
    for (std::size_t o = 0; o < a.pixels().size(); o += 4) {
      if (a.pixels()[o] != b.pixels()[o] || a.pixels()[o + 1] != b.pixels()[o + 1] ||
          a.pixels()[o + 2] != b.pixels()[o + 2] || a.pixels()[o + 3] != b.pixels()[o + 3]) {
        ++diff;
      }
    }
    return diff;
  };

  // A single large scroll via blit + band re-raster must match a full render.
  for (const int scroll : {1, 40, 53, 120, 200}) {
    paint::Rasterizer ref(w, h);
    page.RasterizeFull(ref, static_cast<float>(scroll), nullptr);
    paint::Rasterizer blit(w, h);
    page.RasterizeFull(blit, 0.0f, nullptr);
    blit.ShiftRows(0 - scroll);
    page.RasterizeInto(blit, h - scroll, h, static_cast<float>(scroll));
    EXPECT_EQ(count_diff(ref, blit), 0);
  }

  // A sequence of small scrolls (accumulating blits) must match a full render.
  {
    paint::Rasterizer blit(w, h);
    page.RasterizeFull(blit, 0.0f, nullptr);
    int cached = 0;
    for (const int scroll : {40, 80, 120, 160}) {
      const int delta = cached - scroll;
      blit.ShiftRows(delta);
      if (delta > 0) {
        page.RasterizeInto(blit, 0, delta, static_cast<float>(scroll));
      } else {
        page.RasterizeInto(blit, h + delta, h, static_cast<float>(scroll));
      }
      cached = scroll;
    }
    paint::Rasterizer ref(w, h);
    page.RasterizeFull(ref, 160.0f, nullptr);
    EXPECT_EQ(count_diff(ref, blit), 0);
  }

  // Parallel banded rasterization must match serial (FreeType text included).
  {
    base::ThreadPool pool(4);
    paint::Rasterizer serial(w, h);
    page.RasterizeFull(serial, 0.0f, nullptr);
    paint::Rasterizer parallel(w, h);
    page.RasterizeFull(parallel, 0.0f, &pool);
    EXPECT_EQ(count_diff(serial, parallel), 0);
  }
}

} // namespace

} // namespace neko::renderer
