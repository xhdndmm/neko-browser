#include "neko/dom/query.h"
#include "neko/html/parser.h"
#include "neko/style/computed_style.h"
#include "neko/style/style_engine.h"

#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <string_view>

namespace neko::style {
namespace {

std::unique_ptr<dom::Document> MakeDoc(std::string_view html)
{
  return html::Parser(html).Parse();
}

// Returns the computed style of the first element matching |selector|.
const ComputedStyle& Style(StyleEngine& engine, dom::Document& doc, std::string_view selector)
{
  const dom::Element* element = dom::QuerySelector(doc, selector);
  return engine.StyleFor(*element);
}

TEST(StyleTest, CssomPreservesEveryEightBitAlphaAndReducesBoxShorthands)
{
  ComputedStyle style;
  for (int alpha = 0; alpha <= 255; ++alpha) {
    style.color = css::Color{10, 20, 30, static_cast<std::uint8_t>(alpha)};
    const auto value = SerializeForCssom(style).at("color");
    const auto parsed = css::ParseColor(value);
    ASSERT_TRUE(parsed.has_value()) << value;
    EXPECT_EQ(*parsed, *style.color) << value;
    if (alpha == 128) {
      EXPECT_EQ(value, "rgba(10, 20, 30, 0.5)");
    }
    if (alpha == 255) {
      EXPECT_EQ(value, "rgb(10, 20, 30)");
    }
  }
  style.margin_left_auto = style.margin_right_auto = true;
  style.padding_left.value = 1.5F;
  const auto result = SerializeForCssom(style);
  EXPECT_EQ(result.at("margin"), "0px auto");
  EXPECT_EQ(result.at("padding"), "0px 0px 0px 1.5px");
  EXPECT_EQ(result.at("border-width"), "0px");
}

// opacity (CSS Color 4 §3.2): number or percentage, clamped to [0, 1];
// invalid values are ignored (the initial 1 survives).  NOT inherited.
TEST(StyleTest, OpacityParsesClampsAndDoesNotInherit)
{
  auto doc = MakeDoc("<body style=\"opacity: 0.5\">"
                     "<div id=\"half\" style=\"opacity: 0.5\">a</div>"
                     "<div id=\"over\" style=\"opacity: 12\">b</div>"
                     "<div id=\"under\" style=\"opacity: -3\">c</div>"
                     "<div id=\"pct\" style=\"opacity: 25%\">d</div>"
                     "<div id=\"bad\" style=\"opacity: banana\">e</div>"
                     "<div id=\"child\">f</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_FLOAT_EQ(Style(engine, *doc, "#half").opacity, 0.5f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#over").opacity, 1.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#under").opacity, 0.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#pct").opacity, 0.25f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#bad").opacity, 1.0f);
  // Non-inherited: the child of a 0.5 body starts back at 1.
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#child").opacity, 1.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "body").opacity, 0.5f);
}

// :checked (Selectors 4 / HTML §4.10.5.3) matches a checkable input's
// checkedness and a selected <option>.  This engine models checkedness as
// the `checked` content attribute (the same source the JS `checked` binding
// and the widget paint read).
TEST(StyleTest, CheckedPseudoClassMatchesCheckableState)
{
  auto doc = MakeDoc("<style>input:checked { color: #ff0000 }</style>"
                     "<body>"
                     "<input id=\"on\" type=\"checkbox\" checked>"
                     "<input id=\"off\" type=\"checkbox\">"
                     "<input id=\"ron\" type=\"RADIO\" checked>"
                     "<input id=\"text\" type=\"text\" checked>"
                     "<select><option id=\"sel\" selected>x</option>"
                     "<option id=\"unsel\">y</option></select>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  auto matches = [&doc](const char* selector) {
    return dom::QuerySelector(*doc, selector) != nullptr;
  };
  EXPECT_TRUE(matches("#on:checked"));
  EXPECT_FALSE(matches("#off:checked"));
  EXPECT_TRUE(matches("#ron:checked"));
  // A text input with a stray checked attribute never matches.
  EXPECT_FALSE(matches("#text:checked"));
  EXPECT_TRUE(matches("#sel:checked"));
  EXPECT_FALSE(matches("#unsel:checked"));

  // The css matcher (the cascade) agrees: the rule colours the checked
  // inputs and nothing else.
  EXPECT_EQ(Style(engine, *doc, "#on").color, (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Style(engine, *doc, "#ron").color, (css::Color{255, 0, 0, 255}));
  EXPECT_NE(Style(engine, *doc, "#off").color, (css::Color{255, 0, 0, 255}));
}

// The scoped restyle recomputes the closure an attribute mutation can
// affect: the element's subtree plus its later siblings' subtrees (a mutated
// element can be the left side of `+`/`~`), and nothing else.
TEST(StyleTest, RestyleAffectedCoversSubtreeAndLaterSiblings)
{
  auto doc = MakeDoc("<style>.x { color: #ff0000 } .x + .y { color: #00ff00 }"
                     " .x .z { color: #0000ff }</style>"
                     "<body><div id=\"a\"><span id=\"zs\" class=\"z\">1</span></div>"
                     "<div id=\"b\" class=\"y\">2</div>"
                     "<div id=\"c\" class=\"y\">3</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  dom::Element* a = dom::QuerySelector(*doc, "#a");
  dom::Element* b = dom::QuerySelector(*doc, "#b");
  dom::Element* c = dom::QuerySelector(*doc, "#c");
  dom::Element* z = dom::QuerySelector(*doc, "#zs");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);
  ASSERT_NE(z, nullptr);

  a->SetAttribute("class", "x");
  EXPECT_TRUE(engine.RestyleAffected({a}));
  // The mutated element itself, its descendant, and the adjacent sibling
  // match the new rules.
  EXPECT_EQ(engine.StyleFor(*a).color, (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(engine.StyleFor(*z).color, (css::Color{0, 0, 255, 255}));
  EXPECT_EQ(engine.StyleFor(*b).color, (css::Color{0, 255, 0, 255}));
  // #c is recomputed (a later sibling) but `+` does not reach it: unchanged.
  EXPECT_NE(engine.StyleFor(*c).color, (css::Color{0, 255, 0, 255}));
}

// A mutation whose class matches no rule changes no computed style: the
// scoped restyle reports false so the caller can skip layout entirely.
TEST(StyleTest, RestyleAffectedReportsNoChangeForNoOpMutations)
{
  auto doc = MakeDoc("<style>.x { color: #ff0000 }</style>"
                     "<body><div id=\"a\" class=\"x\">1</div>"
                     "<div id=\"b\">2</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  dom::Element* b = dom::QuerySelector(*doc, "#b");
  ASSERT_NE(b, nullptr);

  b->SetAttribute("class", "matches-nothing");
  EXPECT_FALSE(engine.RestyleAffected({b}));
  // Removing it again is a no-op for the cascade too.
  b->RemoveAttribute("class");
  EXPECT_FALSE(engine.RestyleAffected({b}));
  // A real change is reported.
  dom::Element* a = dom::QuerySelector(*doc, "#a");
  ASSERT_NE(a, nullptr);
  a->RemoveAttribute("class");
  EXPECT_TRUE(engine.RestyleAffected({a}));
  EXPECT_NE(engine.StyleFor(*a).color, (css::Color{255, 0, 0, 255}));
}

// pointer-events (CSS UI 4 §6.6): parses auto/none, inherits, and a
// descendant's auto re-enables hit testing inside a none subtree.
TEST(StyleTest, PointerEventsParsesAndInherits)
{
  auto doc = MakeDoc("<body style=\"pointer-events:none\">"
                     "<div id=\"a\">x</div>"
                     "<div id=\"b\" style=\"pointer-events:auto\">y</div>"
                     "<div id=\"c\" style=\"pointer-events:fill\">z</div>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_EQ(Style(engine, *doc, "body").pointer_events, PointerEvents::kNone);
  // Inherited by default...
  EXPECT_EQ(Style(engine, *doc, "#a").pointer_events, PointerEvents::kNone);
  // ...opted back in explicitly...
  EXPECT_EQ(Style(engine, *doc, "#b").pointer_events, PointerEvents::kAuto);
  // ...and an SVG paint keyword is not a hit-testing value: keep the inherited
  // state.
  EXPECT_EQ(Style(engine, *doc, "#c").pointer_events, PointerEvents::kNone);
}

TEST(StyleTest, UaDefaults)
{
  auto doc = MakeDoc("<html><head><style>p{}</style></head><body><div>x</div><span>y</span><p>z</"
                     "p></body></html>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_EQ(Style(engine, *doc, "body").display, Display::kBlock);
  EXPECT_EQ(Style(engine, *doc, "div").display, Display::kBlock);
  EXPECT_EQ(Style(engine, *doc, "span").display, Display::kInline);
  EXPECT_EQ(Style(engine, *doc, "style").display, Display::kNone);
  // p margin: 1em = 16px at default font size.
  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_FLOAT_EQ(p.margin_top.value, 16.0f);
  EXPECT_FLOAT_EQ(p.margin_bottom.value, 16.0f);
  EXPECT_FLOAT_EQ(p.font_size, 16.0f);
}

TEST(StyleTest, DisplayInlineBlock)
{
  // display:inline-block must be its own Display kind (not folded into
  // display:inline) so layout can treat it as an atomic block box.
  auto doc = MakeDoc("<body><div style=\"display:block\">b</div>"
                     "<span style=\"display:inline-block\">ib</span></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "body").display, Display::kBlock);
  EXPECT_EQ(Style(engine, *doc, "div").display, Display::kBlock);
  EXPECT_EQ(Style(engine, *doc, "span").display, Display::kInlineBlock);
}

TEST(StyleTest, FillAndStrokeAreInheritedSvgPaintProperties)
{
  // The inline-SVG serializer re-embeds the used values into the markup, so
  // the computed model must carry inheritance, `none` and the currentColor
  // marker (each element resolves it against its own color).
  auto doc = MakeDoc("<body><svg style=\"fill:#ff0000;stroke:none\">"
                     "<rect id=\"inherits\"/><rect id=\"own\" style=\"fill:none\"/>"
                     "<rect id=\"cur\" style=\"fill:currentColor\"/></svg></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& inherits = Style(engine, *doc, "#inherits");
  ASSERT_TRUE(inherits.fill.has_value());
  EXPECT_EQ(inherits.fill->r, 255);
  EXPECT_EQ(inherits.fill->g, 0);
  EXPECT_TRUE(inherits.stroke_none);
  const ComputedStyle& own = Style(engine, *doc, "#own");
  EXPECT_TRUE(own.fill_none);
  EXPECT_FALSE(own.fill.has_value());
  const ComputedStyle& cur = Style(engine, *doc, "#cur");
  EXPECT_TRUE(cur.fill_current);
  EXPECT_FALSE(cur.fill.has_value());
}

TEST(StyleTest, FloatParsesLeftRightNone)
{
  auto doc = MakeDoc("<body><div style=\"float:left\">a</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "div").floating, Float::kLeft);

  auto doc2 = MakeDoc("<body><div style=\"float:right\">b</div></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*doc2);
  EXPECT_EQ(Style(engine2, *doc2, "div").floating, Float::kRight);

  auto doc3 = MakeDoc("<body><div>c</div></body>");
  StyleEngine engine3;
  engine3.ApplyStyles(*doc3);
  EXPECT_EQ(Style(engine3, *doc3, "div").floating, Float::kNone);
}

TEST(StyleTest, DisplayFlexParses)
{
  auto doc = MakeDoc("<body><div style=\"display:flex\">a</div>"
                     "<span style=\"display:inline-flex\">b</span></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "div").display, Display::kFlex);
  EXPECT_EQ(Style(engine, *doc, "span").display, Display::kInlineFlex);
}

TEST(StyleTest, FlexContainerPropertiesParse)
{
  auto doc = MakeDoc("<body><div style=\"display:flex; flex-direction:column; flex-wrap:wrap; "
                     "justify-content:space-between; align-items:center; align-content:flex-end; "
                     "gap:12px 8px; row-gap:5px\">a</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_EQ(s.flex_direction, FlexDirection::kColumn);
  EXPECT_EQ(s.flex_wrap, FlexWrap::kWrap);
  EXPECT_EQ(s.justify_content, JustifyContent::kSpaceBetween);
  EXPECT_EQ(s.align_items, AlignItems::kCenter);
  EXPECT_EQ(s.align_content, AlignContent::kFlexEnd);
  // gap shorthand is overridden by the later row-gap declaration.
  EXPECT_FLOAT_EQ(s.row_gap, 5.0f);
  EXPECT_FLOAT_EQ(s.column_gap, 8.0f);
}

TEST(StyleTest, FlexItemPropertiesParse)
{
  auto doc = MakeDoc("<body><div style=\"display:flex\"><p style=\"flex-grow:2; flex-shrink:0; "
                     "flex-basis:120px\">x</p></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_FLOAT_EQ(p.flex_grow, 2.0f);
  EXPECT_FLOAT_EQ(p.flex_shrink, 0.0f);
  ASSERT_TRUE(p.flex_basis.has_value());
  EXPECT_FLOAT_EQ(p.flex_basis.value().value, 120.0f);
  EXPECT_FALSE(p.flex_basis.value().percent);
}

TEST(StyleTest, FlexShorthandSingleNumber)
{
  // flex: 1 == flex: 1 1 0.
  auto doc = MakeDoc("<body><div style=\"display:flex\"><p style=\"flex:1\">x</p></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_FLOAT_EQ(p.flex_grow, 1.0f);
  EXPECT_FLOAT_EQ(p.flex_shrink, 1.0f);
  ASSERT_TRUE(p.flex_basis.has_value());
  EXPECT_FLOAT_EQ(p.flex_basis.value().value, 0.0f);
}

TEST(StyleTest, FlexShorthandKeywords)
{
  // flex: none == flex: 0 0 auto (CSS Flexbox 1 §7.1).
  auto doc = MakeDoc("<body><div style=\"display:flex\"><p style=\"flex:none\">x</p></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_FLOAT_EQ(p.flex_grow, 0.0f);
  EXPECT_FLOAT_EQ(p.flex_shrink, 0.0f);
  EXPECT_FALSE(p.flex_basis.has_value()); // auto

  // flex: auto == flex: 1 1 auto.
  auto doc2 =
      MakeDoc("<body><div style=\"display:flex\"><p style=\"flex:auto\">x</p></div></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*doc2);
  const ComputedStyle& p2 = Style(engine2, *doc2, "p");
  EXPECT_FLOAT_EQ(p2.flex_grow, 1.0f);
  EXPECT_FLOAT_EQ(p2.flex_shrink, 1.0f);
  EXPECT_FALSE(p2.flex_basis.has_value());
}

TEST(StyleTest, FlexShorthandTwoAndThreeValues)
{
  // flex: 2 30px -> grow 2, shrink 1 (default), basis 30px.
  auto doc =
      MakeDoc("<body><div style=\"display:flex\"><p style=\"flex:2 30px\">x</p></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_FLOAT_EQ(p.flex_grow, 2.0f);
  EXPECT_FLOAT_EQ(p.flex_shrink, 1.0f);
  ASSERT_TRUE(p.flex_basis.has_value());
  EXPECT_FLOAT_EQ(p.flex_basis.value().value, 30.0f);

  // flex: 1 1 -> grow 1, shrink 1, basis 0 (omitted basis).
  auto doc2 = MakeDoc("<body><div style=\"display:flex\"><p style=\"flex:1 1\">x</p></div></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*doc2);
  const ComputedStyle& p2 = Style(engine2, *doc2, "p");
  EXPECT_FLOAT_EQ(p2.flex_grow, 1.0f);
  EXPECT_FLOAT_EQ(p2.flex_shrink, 1.0f);
  ASSERT_TRUE(p2.flex_basis.has_value());
  EXPECT_FLOAT_EQ(p2.flex_basis.value().value, 0.0f);

  // flex: 2 1 40px.
  auto doc3 =
      MakeDoc("<body><div style=\"display:flex\"><p style=\"flex:2 1 40px\">x</p></div></body>");
  StyleEngine engine3;
  engine3.ApplyStyles(*doc3);
  const ComputedStyle& p3 = Style(engine3, *doc3, "p");
  EXPECT_FLOAT_EQ(p3.flex_grow, 2.0f);
  EXPECT_FLOAT_EQ(p3.flex_shrink, 1.0f);
  ASSERT_TRUE(p3.flex_basis.has_value());
  EXPECT_FLOAT_EQ(p3.flex_basis.value().value, 40.0f);
}

TEST(StyleTest, FlexOrderAndAlignSelfParse)
{
  auto doc = MakeDoc("<body><div style=\"display:flex\"><p style=\"order:3; "
                     "align-self:flex-end\">x</p></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_EQ(p.order, 3);
  ASSERT_TRUE(p.align_self.has_value());
  EXPECT_EQ(p.align_self.value(), AlignItems::kFlexEnd);
}

TEST(StyleTest, AlignSelfAutoIsUnset)
{
  auto doc = MakeDoc("<body><div style=\"display:flex\"><p style=\"align-self:auto\">x</p>"
                     "</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_FALSE(p.align_self.has_value());
}

TEST(StyleTest, MinMaxSizesParse)
{
  auto doc = MakeDoc("<body><div style=\"min-width:10px; max-width:50%; min-height:5px; "
                     "max-height:none\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  ASSERT_TRUE(s.min_width.has_value());
  EXPECT_FLOAT_EQ(s.min_width.value().value, 10.0f);
  ASSERT_TRUE(s.max_width.has_value());
  EXPECT_TRUE(s.max_width.value().percent);
  EXPECT_FLOAT_EQ(s.max_width.value().value, 50.0f);
  ASSERT_TRUE(s.min_height.has_value());
  EXPECT_FLOAT_EQ(s.min_height.value().value, 5.0f);
  // max-height: none means "no constraint".
  EXPECT_FALSE(s.max_height.has_value());
}

TEST(StyleTest, AutoMarginsParseLonghandAndShorthand)
{
  auto longhand = MakeDoc("<body><div style=\"margin-left:auto; margin-top:auto\">x</div></body>");
  StyleEngine engine1;
  engine1.ApplyStyles(*longhand);
  const ComputedStyle& l = Style(engine1, *longhand, "div");
  EXPECT_TRUE(l.margin_left_auto);
  EXPECT_TRUE(l.margin_top_auto);
  EXPECT_FALSE(l.margin_right_auto);
  EXPECT_FALSE(l.margin_bottom_auto);

  auto shorthand = MakeDoc("<body><div style=\"margin:0 auto\">x</div></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*shorthand);
  const ComputedStyle& s = Style(engine2, *shorthand, "div");
  // "margin: 0 auto" -> top/bottom 0, left/right auto.
  EXPECT_FALSE(s.margin_top_auto);
  EXPECT_TRUE(s.margin_right_auto);
  EXPECT_FALSE(s.margin_bottom_auto);
  EXPECT_TRUE(s.margin_left_auto);
}

TEST(StyleTest, ShorthandDoesNotOverrideHigherPriorityLonghand)
{
  // CSS Cascade 5 §6.1: a shorthand expands to its longhands at its own
  // priority.  Margin/padding used to be applied after the longhands
  // regardless of specificity, importance or source order, so baidu.com's
  // `.s-hotsearch-wrapper { margin: 45px auto 0 }` beat the id-specific
  // margin-top: min(...) rule and moved the hot-search block 34px up.
  auto doc = MakeDoc("<style>"
                     "#x { margin-top: 120px; }"
                     ".cls { margin: 45px auto 0; }"
                     ".p .y { margin-top: 120px; }"
                     ".y { margin: 45px auto 0; }"
                     ".z { margin-top: 30px !important; }"
                     ".z { margin: 45px auto 0; }"
                     "#q { padding-top: 40px; }"
                     ".q { padding: 5px; }"
                     "</style>"
                     "<body><div id=x class=cls></div><div class=p><div class=y></div></div>"
                     "<div class=z></div><div id=q class=q></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  // id beats class: the shorthand must not overwrite margin-top, but it still
  // owns the sides no longhand declares.
  const ComputedStyle& x = Style(engine, *doc, "#x");
  EXPECT_FLOAT_EQ(x.margin_top.value, 120.0f);
  EXPECT_FLOAT_EQ(x.margin_bottom.value, 0.0f);
  EXPECT_TRUE(x.margin_left_auto);
  EXPECT_TRUE(x.margin_right_auto);

  // Descendant combinator (0,2,0) beats the plain class shorthand (0,1,0).
  const ComputedStyle& y = Style(engine, *doc, ".y");
  EXPECT_FLOAT_EQ(y.margin_top.value, 120.0f);

  // !important longhand beats a later normal shorthand.
  const ComputedStyle& z = Style(engine, *doc, ".z");
  EXPECT_FLOAT_EQ(z.margin_top.value, 30.0f);
  EXPECT_FLOAT_EQ(z.margin_left.value, 0.0f);
  EXPECT_TRUE(z.margin_left_auto);

  // Same rule for the padding shorthand.
  const ComputedStyle& q = Style(engine, *doc, "#q");
  EXPECT_FLOAT_EQ(q.padding_top.value, 40.0f);
  EXPECT_FLOAT_EQ(q.padding_left.value, 5.0f);
}

TEST(StyleTest, HeadingIsBlock)
{
  auto doc = MakeDoc("<body><h1>x</h1><h2>y</h2></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_EQ(Style(engine, *doc, "h1").display, Display::kBlock);
  EXPECT_EQ(Style(engine, *doc, "h2").display, Display::kBlock);
}

TEST(StyleTest, DisplayGridParses)
{
  auto doc = MakeDoc("<body><div style=\"display:grid\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "div").display, Display::kGrid);
}

TEST(StyleTest, GridTrackListParses)
{
  auto doc = MakeDoc("<body><div style=\"grid-template-columns:100px 1fr auto "
                     "repeat(2, 50px)\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  ASSERT_EQ(s.grid_template_columns.size(), 5u);
  EXPECT_EQ(s.grid_template_columns[0].kind, GridTrack::Kind::kFixed);
  EXPECT_FLOAT_EQ(s.grid_template_columns[0].length, 100.0f);
  EXPECT_EQ(s.grid_template_columns[1].kind, GridTrack::Kind::kFr);
  EXPECT_FLOAT_EQ(s.grid_template_columns[1].fr, 1.0f);
  EXPECT_EQ(s.grid_template_columns[2].kind, GridTrack::Kind::kAuto);
  EXPECT_EQ(s.grid_template_columns[3].kind, GridTrack::Kind::kFixed);
  EXPECT_FLOAT_EQ(s.grid_template_columns[3].length, 50.0f);
  EXPECT_EQ(s.grid_template_columns[4].kind, GridTrack::Kind::kFixed);
  EXPECT_FLOAT_EQ(s.grid_template_columns[4].length, 50.0f);
}

TEST(StyleTest, GridTrackPercentAndMinMaxContent)
{
  auto doc = MakeDoc("<body><div style=\"grid-template-columns:25% min-content max-content; "
                     "grid-template-rows:30px\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  ASSERT_EQ(s.grid_template_columns.size(), 3u);
  EXPECT_EQ(s.grid_template_columns[0].kind, GridTrack::Kind::kFixed);
  EXPECT_FLOAT_EQ(s.grid_template_columns[0].percent, 25.0f);
  EXPECT_EQ(s.grid_template_columns[1].kind, GridTrack::Kind::kMinContent);
  EXPECT_EQ(s.grid_template_columns[2].kind, GridTrack::Kind::kMaxContent);
  ASSERT_EQ(s.grid_template_rows.size(), 1u);
  EXPECT_EQ(s.grid_template_rows[0].kind, GridTrack::Kind::kFixed);
  EXPECT_FLOAT_EQ(s.grid_template_rows[0].length, 30.0f);
}

TEST(StyleTest, GridPlacementParses)
{
  auto doc = MakeDoc("<body><div style=\"grid-column:2 / span 3; grid-row:span 2\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_EQ(s.grid_column_start.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_column_start.line, 2);
  EXPECT_EQ(s.grid_column_end.kind, GridPlacement::Kind::kSpan);
  EXPECT_EQ(s.grid_column_end.span, 3);
  EXPECT_EQ(s.grid_row_start.kind, GridPlacement::Kind::kAuto);
  EXPECT_EQ(s.grid_row_end.kind, GridPlacement::Kind::kSpan);
  EXPECT_EQ(s.grid_row_end.span, 2);
}

TEST(StyleTest, GridPlacementLonghandsAndSingleLine)
{
  auto doc = MakeDoc("<body><div style=\"grid-column-start:3; grid-column-end:5; "
                     "grid-row:4\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_EQ(s.grid_column_start.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_column_start.line, 3);
  EXPECT_EQ(s.grid_column_end.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_column_end.line, 5);
  // "grid-row: 4" sets only the start line.
  EXPECT_EQ(s.grid_row_start.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_row_start.line, 4);
  EXPECT_EQ(s.grid_row_end.kind, GridPlacement::Kind::kAuto);
}

TEST(StyleTest, GridMinmaxParses)
{
  auto doc =
      MakeDoc("<body><div style=\"grid-template-columns:minmax(0px, 1fr) minmax(100px, 200px) "
              "minmax(min-content, 100px) minmax(120px, 120px)\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  ASSERT_EQ(s.grid_template_columns.size(), 4u);
  // minmax(0px, 1fr): a flexible track with a 0 minimum (the common idiom).
  const GridTrack& fr = s.grid_template_columns[0];
  EXPECT_EQ(fr.kind, GridTrack::Kind::kFr);
  EXPECT_FLOAT_EQ(fr.fr, 1.0f);
  ASSERT_TRUE(fr.min_size.has_value());
  EXPECT_FLOAT_EQ(fr.min_size.value().value, 0.0f);
  // minmax(100px, 200px): auto-sized and clamped into the range.
  const GridTrack& clamp = s.grid_template_columns[1];
  EXPECT_EQ(clamp.kind, GridTrack::Kind::kAuto);
  ASSERT_TRUE(clamp.min_size.has_value());
  EXPECT_FLOAT_EQ(clamp.min_size.value().value, 100.0f);
  ASSERT_TRUE(clamp.max_size.has_value());
  EXPECT_FLOAT_EQ(clamp.max_size.value().value, 200.0f);
  // minmax(min-content, 100px): min-content kind with a max clamp.
  const GridTrack& mc = s.grid_template_columns[2];
  EXPECT_EQ(mc.kind, GridTrack::Kind::kMinContent);
  EXPECT_TRUE(mc.min_is_min_content);
  ASSERT_TRUE(mc.max_size.has_value());
  EXPECT_FLOAT_EQ(mc.max_size.value().value, 100.0f);
  // minmax(120px, 120px): a fixed track.
  const GridTrack& fixed = s.grid_template_columns[3];
  EXPECT_EQ(fixed.kind, GridTrack::Kind::kFixed);
  EXPECT_FLOAT_EQ(fixed.length, 120.0f);
}

TEST(StyleTest, GridNamedLinesParse)
{
  auto doc =
      MakeDoc("<body><div style=\"grid-template-columns:[a] 100px [b c] 1fr [d]\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  ASSERT_EQ(s.grid_template_columns.size(), 2u);
  ASSERT_EQ(s.grid_column_lines.size(), 3u);
  ASSERT_EQ(s.grid_column_lines[0].size(), 1u);
  EXPECT_EQ(s.grid_column_lines[0][0], "a");
  ASSERT_EQ(s.grid_column_lines[1].size(), 2u);
  EXPECT_EQ(s.grid_column_lines[1][0], "b");
  EXPECT_EQ(s.grid_column_lines[1][1], "c");
  ASSERT_EQ(s.grid_column_lines[2].size(), 1u);
  EXPECT_EQ(s.grid_column_lines[2][0], "d");
}

TEST(StyleTest, GridRepeatWithNamedLines)
{
  auto doc =
      MakeDoc("<body><div style=\"grid-template-columns:repeat(2, [x] 50px)\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  ASSERT_EQ(s.grid_template_columns.size(), 2u);
  ASSERT_EQ(s.grid_column_lines.size(), 3u);
  ASSERT_EQ(s.grid_column_lines[0].size(), 1u);
  EXPECT_EQ(s.grid_column_lines[0][0], "x");
  ASSERT_EQ(s.grid_column_lines[1].size(), 1u);
  EXPECT_EQ(s.grid_column_lines[1][0], "x");
  EXPECT_TRUE(s.grid_column_lines[2].empty());
}

TEST(StyleTest, GridRepeatCountIsClamped)
{
  // Regression (remote CPU/allocation DoS): the repeat() count came straight
  // from the stylesheet into a loop that materialised that many GridTrack
  // structs, with static_cast<int> on an unbounded double.  A stylesheet is
  // untrusted remote input, so `repeat(99999999, 1fr)` hung the renderer for
  // over a minute.  Counts are now clamped.
  for (const char* count : {"99999999", "4294967296", "1e300"}) {
    auto doc = MakeDoc("<body><div style=\"grid-template-columns:repeat(" + std::string(count) +
                       ", 1fr)\">x</div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    const ComputedStyle& s = Style(engine, *doc, "div");
    EXPECT_LE(s.grid_template_columns.size(), 1000u) << "count=" << count;
  }
  // A count inside the budget is honoured exactly.
  auto ok = MakeDoc("<body><div style=\"grid-template-columns:repeat(7, 1fr)\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*ok);
  EXPECT_EQ(Style(engine, *ok, "div").grid_template_columns.size(), 7u);
  // Zero / negative / non-numeric counts produce no tracks rather than a huge
  // number of them.
  for (const char* bad : {"0", "-5", "abc"}) {
    auto doc = MakeDoc("<body><div style=\"grid-template-columns:repeat(" + std::string(bad) +
                       ", 1fr)\">x</div></body>");
    StyleEngine e2;
    e2.ApplyStyles(*doc);
    EXPECT_TRUE(Style(e2, *doc, "div").grid_template_columns.empty()) << "count=" << bad;
  }
}

TEST(StyleTest, GridSpanIsClamped)
{
  // Same class of problem: `span N` drives the layout occupancy grid, so an
  // unbounded value turns a few bytes of CSS into a huge allocation.  A single
  // "span N" in the `grid-row` shorthand lands on the *end* line.
  for (const char* span : {"100000000", "4294967296", "1e300"}) {
    auto doc =
        MakeDoc("<body><div style=\"grid-row:span " + std::string(span) + "\">x</div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    EXPECT_LE(Style(engine, *doc, "div").grid_row_end.span, 1000) << "span=" << span;
  }
  for (const char* span : {"100000000", "4294967296"}) {
    auto doc = MakeDoc("<body><div style=\"grid-row-start:span " + std::string(span) +
                       "\">x</div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    EXPECT_LE(Style(engine, *doc, "div").grid_row_start.span, 1000) << "span=" << span;
  }
  // A span inside the budget is exact.
  auto ok = MakeDoc("<body><div style=\"grid-row-start:span 4\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*ok);
  EXPECT_EQ(Style(engine, *ok, "div").grid_row_start.span, 4);
}

TEST(StyleTest, GridTemplateAreasParse)
{
  auto doc = MakeDoc(
      "<body><div style=\"grid-template-areas:'header header' 'side main'\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  ASSERT_EQ(s.grid_template_areas.size(), 2u);
  ASSERT_EQ(s.grid_template_areas[0].size(), 2u);
  EXPECT_EQ(s.grid_template_areas[0][0], "header");
  EXPECT_EQ(s.grid_template_areas[0][1], "header");
  EXPECT_EQ(s.grid_template_areas[1][0], "side");
  EXPECT_EQ(s.grid_template_areas[1][1], "main");
}

TEST(StyleTest, GridTemplateAreasRejectsNonRectangular)
{
  auto doc = MakeDoc("<body><div style=\"grid-template-areas:'a a' 'b'\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_TRUE(s.grid_template_areas.empty());
}

TEST(StyleTest, GridAutoFlowParses)
{
  auto doc = MakeDoc("<body>"
                     "<div id=\"a\" style=\"grid-auto-flow:row\">1</div>"
                     "<div id=\"b\" style=\"grid-auto-flow:column\">2</div>"
                     "<div id=\"c\" style=\"grid-auto-flow:dense\">3</div>"
                     "<div id=\"d\" style=\"grid-auto-flow:row dense\">4</div>"
                     "<div id=\"e\" style=\"grid-auto-flow:column dense\">5</div>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#a").grid_auto_flow, GridAutoFlow::kRow);
  EXPECT_EQ(Style(engine, *doc, "#b").grid_auto_flow, GridAutoFlow::kColumn);
  EXPECT_EQ(Style(engine, *doc, "#c").grid_auto_flow, GridAutoFlow::kRowDense);
  EXPECT_EQ(Style(engine, *doc, "#d").grid_auto_flow, GridAutoFlow::kRowDense);
  EXPECT_EQ(Style(engine, *doc, "#e").grid_auto_flow, GridAutoFlow::kColumnDense);
}

TEST(StyleTest, GridNamedPlacementParses)
{
  auto doc = MakeDoc(
      "<body><div style=\"grid-column:sidebar-start / span 2; grid-row:span main\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_EQ(s.grid_column_start.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_column_start.name, "sidebar-start");
  EXPECT_EQ(s.grid_column_end.kind, GridPlacement::Kind::kSpan);
  EXPECT_TRUE(s.grid_column_end.name.empty());
  EXPECT_EQ(s.grid_column_end.span, 2);
  EXPECT_EQ(s.grid_row_end.kind, GridPlacement::Kind::kSpan);
  EXPECT_EQ(s.grid_row_end.name, "main");
}

TEST(StyleTest, GridAreaShorthandParses)
{
  auto doc = MakeDoc("<body><div style=\"grid-area:header\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_EQ(s.grid_row_start.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_row_start.name, "header-start");
  EXPECT_EQ(s.grid_column_start.name, "header-start");
  EXPECT_EQ(s.grid_row_end.name, "header-end");
  EXPECT_EQ(s.grid_column_end.name, "header-end");
}

TEST(StyleTest, GridNegativeLinesParse)
{
  auto doc = MakeDoc("<body><div style=\"grid-column:1 / -1\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_EQ(s.grid_column_start.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_column_start.line, 1);
  EXPECT_EQ(s.grid_column_end.kind, GridPlacement::Kind::kLine);
  EXPECT_EQ(s.grid_column_end.line, -1);
}

TEST(StyleTest, InlineGridDisplayParses)
{
  auto doc = MakeDoc("<body><div style=\"display:inline-grid\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "div").display, Display::kInlineGrid);
}

TEST(StyleTest, SpecificityCascade)
{
  auto doc = MakeDoc("<style>p { color: red; font-size: 20px; } .note { color: blue; }</style>"
                     "<body><p class=\"note\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& style = Style(engine, *doc, "p");
  // .note (0,1,0) beats p (0,0,1) for color; font-size comes from p.
  ASSERT_TRUE(style.color.has_value());
  EXPECT_EQ(style.color.value(), (css::Color{0, 0, 255, 255}));
  EXPECT_FLOAT_EQ(style.font_size, 20.0f);
}

TEST(StyleTest, InlineStyleBeatsSelectors)
{
  auto doc = MakeDoc("<style>.note { color: blue; }</style>"
                     "<body><p class=\"note\" style=\"color: green\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& style = Style(engine, *doc, "p");
  ASSERT_TRUE(style.color.has_value());
  EXPECT_EQ(style.color.value(), (css::Color{0, 128, 0, 255}));
}

// The cascade rule index buckets rules by the key of their rightmost compound
// selector (id / class / tag / universal); every path must still match.
TEST(StyleTest, CascadeBucketsMatchByRightmostKey)
{
  auto doc = MakeDoc("<style>"
                     "#by-id { color: red; }"        // id bucket
                     ".by-class { color: blue; }"    // class bucket
                     ".multi.a { font-size: 30px; }" // each class bucket
                     "em { color: green; }"          // tag bucket
                     "* { margin-top: 5px; }"        // universal bucket
                     "</style>"
                     "<body>"
                     "<p id=\"by-id\">a</p>"
                     "<p class=\"by-class\">b</p>"
                     "<p class=\"multi\">c</p>"
                     "<p class=\"a\">d</p>"
                     "<p class=\"multi a\">e</p>"
                     "<em>f</em>"
                     "<b>g</b>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_EQ(Style(engine, *doc, "#by-id").color.value(), (css::Color{255, 0, 0, 255}));
  EXPECT_EQ(Style(engine, *doc, ".by-class").color.value(), (css::Color{0, 0, 255, 255}));
  // .multi.a requires BOTH classes: neither .multi nor .a alone matches.
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".multi").font_size, 16.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".a").font_size, 16.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".multi.a").font_size, 30.0f);
  EXPECT_EQ(Style(engine, *doc, "em").color.value(), (css::Color{0, 128, 0, 255}));
  // Universal bucket applies to every element (em/b have no UA margin).
  EXPECT_FLOAT_EQ(Style(engine, *doc, "em").margin_top.value, 5.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "b").margin_top.value, 5.0f);
}

TEST(StyleTest, ImportantBeatsInline)
{
  auto doc = MakeDoc("<style>.note { color: blue !important; }</style>"
                     "<body><p class=\"note\" style=\"color: green\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& style = Style(engine, *doc, "p");
  ASSERT_TRUE(style.color.has_value());
  EXPECT_EQ(style.color.value(), (css::Color{0, 0, 255, 255}));
}

TEST(StyleTest, Inheritance)
{
  auto doc = MakeDoc("<body><div style=\"color: red; font-size: 24px\"><p>x</p></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& p = Style(engine, *doc, "p");
  ASSERT_TRUE(p.color.has_value());
  EXPECT_EQ(p.color.value(), (css::Color{255, 0, 0, 255}));
  EXPECT_FLOAT_EQ(p.font_size, 24.0f);
}

TEST(StyleTest, CssWideKeywordsInheritInitialUnset)
{
  // Regression: `inherit` / `initial` / `unset` / `revert` apply to every
  // property, but each per-property handler only recognised its own keywords,
  // so an unrecognised value fell through to the *initial* value.  That made
  // `color: inherit` resolve to black instead of the parent's colour, and
  // `display: inherit` replace the UA sheet's `block` with the initial
  // `inline` -- silently destroying the block layout of the element.
  {
    auto doc = MakeDoc("<body><div id=a style=\"color: green\">"
                       "<div id=b style=\"color: inherit\">x</div></div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    const ComputedStyle& b = Style(engine, *doc, "#b");
    ASSERT_TRUE(b.color.has_value());
    EXPECT_EQ(b.color.value(), (css::Color{0, 128, 0, 255}));
  }
  {
    auto doc = MakeDoc("<body><div id=a style=\"color: green\">"
                       "<div id=b style=\"color: initial\">x</div></div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    const ComputedStyle& b = Style(engine, *doc, "#b");
    // The parent's green must not survive.  This engine represents the initial
    // colour as "unset" (paint falls back to black) rather than an explicit
    // black, so the assertion is that the computed value is no longer the
    // inherited green -- which is what distinguishes `initial` from `inherit`.
    EXPECT_NE(b.color, std::optional<css::Color>(css::Color{0, 128, 0, 255}));
  }
  // `unset` on an inherited property means `inherit`.
  {
    auto doc = MakeDoc("<body><div id=a style=\"color: green\">"
                       "<div id=b style=\"color: unset\">x</div></div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    const ComputedStyle& b = Style(engine, *doc, "#b");
    ASSERT_TRUE(b.color.has_value());
    EXPECT_EQ(b.color.value(), (css::Color{0, 128, 0, 255}));
  }
  // display: inherit must copy the parent rather than falling back to inline.
  {
    auto doc = MakeDoc("<body><div id=a style=\"display: block\">"
                       "<div id=b style=\"display: inherit\">x</div></div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    EXPECT_EQ(Style(engine, *doc, "#b").display, Display::kBlock);
  }
  // display: initial / revert are the initial value, `inline`.
  {
    auto doc = MakeDoc("<body><div id=a style=\"display: block\">"
                       "<div id=b style=\"display: initial\">x</div></div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    EXPECT_EQ(Style(engine, *doc, "#b").display, Display::kInline);
  }
  // A UA-styled element with an author `display: inherit` follows its parent:
  // the author declaration outranks the UA sheet, which in turn outranks plain
  // inheritance.
  {
    auto doc = MakeDoc("<body><div id=a style=\"display: block\">"
                       "<span id=b style=\"display: inherit\">x</span></div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    EXPECT_EQ(Style(engine, *doc, "#b").display, Display::kBlock);
  }
  // The other inherited properties resolve the same way.
  {
    auto doc = MakeDoc("<body><div style=\"font-size: 24px; line-height: 40px; "
                       "text-align: center; white-space: pre\">"
                       "<p id=p style=\"font-size: inherit; line-height: inherit; "
                       "text-align: inherit; white-space: inherit\">x</p></div></body>");
    StyleEngine engine;
    engine.ApplyStyles(*doc);
    const ComputedStyle& p = Style(engine, *doc, "#p");
    EXPECT_FLOAT_EQ(p.font_size, 24.0f);
    EXPECT_FLOAT_EQ(p.line_height, 40.0f);
    EXPECT_EQ(p.text_align, TextAlign::kCenter);
    EXPECT_EQ(p.white_space, WhiteSpace::kPre);
  }
}

TEST(StyleTest, PointSizedFontsAndCalculatedLengthsUseTheSameScale)
{
  auto doc = MakeDoc("<style>div{font-size:10pt}p{font:8pt/12pt sans-serif;"
                     "width:calc(1in - 6pt)}@media (min-width:6in){p{height:1pc}}</style>"
                     "<body><div><p>links</p></div></body>");
  StyleEngine engine;
  engine.SetViewport(600, 400);
  engine.ApplyStyles(*doc);
  EXPECT_NEAR(Style(engine, *doc, "div").font_size, 40.0f / 3, 0.001f);
  const auto& p = Style(engine, *doc, "p");
  EXPECT_NEAR(p.font_size, 32.0f / 3, 0.001f);
  EXPECT_FLOAT_EQ(p.line_height, 16);
  ASSERT_TRUE(p.width);
  EXPECT_FLOAT_EQ(p.width->calc.offset, 88);
  ASSERT_TRUE(p.height);
  EXPECT_FLOAT_EQ(p.height->value, 16);
}

TEST(StyleTest, EmFontSizeResolution)
{
  auto doc = MakeDoc(
      "<body><div style=\"font-size: 16px\"><p style=\"font-size: 2em\">x</p></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_FLOAT_EQ(p.font_size, 32.0f);
}

TEST(StyleTest, LineHeightScalesWithFontSize)
{
  auto doc = MakeDoc("<body><h1>x</h1></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& h1 = Style(engine, *doc, "h1");
  EXPECT_FLOAT_EQ(h1.font_size, 32.0f);   // 2em
  EXPECT_FLOAT_EQ(h1.line_height, 38.4f); // 32 * 1.2 (was stuck at 19.2)
}

TEST(StyleTest, FontStyleParsesItalic)
{
  auto doc = MakeDoc(
      "<body><p>plain</p><div style=\"font-style: italic\">it</div><i>ua</i><b>bold</b></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_FALSE(Style(engine, *doc, "p").font_italic);
  EXPECT_TRUE(Style(engine, *doc, "div").font_italic);  // inline style
  EXPECT_TRUE(Style(engine, *doc, "i").font_italic);    // UA: i, em
  EXPECT_EQ(Style(engine, *doc, "b").font_weight, 700); // UA: b, strong
  EXPECT_EQ(Style(engine, *doc, "p").font_weight, 400);
}

TEST(StyleTest, WidthHeightAndBackground)
{
  auto doc = MakeDoc(
      "<body><div style=\"width: 200px; height: 100px; background-color: #ff0000\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& style = Style(engine, *doc, "div");
  ASSERT_TRUE(style.width.has_value());
  EXPECT_FLOAT_EQ(style.width.value().value, 200.0f);
  ASSERT_TRUE(style.height.has_value());
  EXPECT_FLOAT_EQ(style.height.value().value, 100.0f);
  ASSERT_TRUE(style.background_color.has_value());
  EXPECT_EQ(style.background_color.value(), (css::Color{255, 0, 0, 255}));
}

TEST(StyleTest, BackgroundPositionUsesSignedLengthsAndRespectsTheCascade)
{
  auto doc = MakeDoc(R"HTML(
    <style>
      div {font-size:12px;background:url(tile.png) 0 -17px repeat-x}
      #x {background-position:calc(50% - 2px) -1.5em;background-repeat:no-repeat}
      #y {background-position:top}
      #z {background-position:120% -15%}
    </style><body><div id="x"></div><div id="y"></div><div id="z"></div></body>
  )HTML");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const auto& x = Style(engine, *doc, "#x");
  EXPECT_FLOAT_EQ(x.background_position_x, 0.5F);
  EXPECT_FLOAT_EQ(x.background_offset_x, -2.0F);
  EXPECT_FLOAT_EQ(x.background_offset_y, -18.0F);
  EXPECT_FALSE(x.background_repeat_x);
  const auto& y = Style(engine, *doc, "#y");
  EXPECT_FLOAT_EQ(y.background_position_x, 0.5F);
  EXPECT_FLOAT_EQ(y.background_position_y, 0.0F);
  EXPECT_FLOAT_EQ(y.background_offset_y, 0.0F);
  const auto& z = Style(engine, *doc, "#z");
  EXPECT_FLOAT_EQ(z.background_position_x, 1.2F);
  EXPECT_FLOAT_EQ(z.background_position_y, -0.15F);
}

// background-repeat / background-position keywords must survive parsing:
// news.cctv.com builds its section backdrops from 1px strips tiled with
// `repeat-x left top`, and losing the repeat flag made the painter smear the
// strip across the whole section (the reported layout collapse).
TEST(StyleTest, BackgroundRepeatAndPositionKeywords)
{
  auto doc = MakeDoc(
      "<body><div style=\"background: #f5f5f5 url(tile.jpg) repeat-x left top\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& style = Style(engine, *doc, "div");
  EXPECT_TRUE(style.background_repeat_x);
  EXPECT_FALSE(style.background_repeat_y);
  EXPECT_FLOAT_EQ(style.background_position_x, 0.0F);
  EXPECT_FLOAT_EQ(style.background_position_y, 0.0F);
  ASSERT_TRUE(style.background_color.has_value());
  EXPECT_EQ(style.background_color.value(), (css::Color{0xf5, 0xf5, 0xf5, 255}));

  // A no-repeat centered banner (the site's ind02 case).
  auto doc2 = MakeDoc(
      "<body><div style=\"background: url(banner.jpg) no-repeat center top\">x</div></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*doc2);
  const ComputedStyle& style2 = Style(engine2, *doc2, "div");
  EXPECT_FALSE(style2.background_repeat_x);
  EXPECT_FALSE(style2.background_repeat_y);
  EXPECT_FLOAT_EQ(style2.background_position_x, 0.5F);
  EXPECT_FLOAT_EQ(style2.background_position_y, 0.0F);

  // Longhands, with the two-value repeat form (x then y) and a percentage.
  auto doc3 = MakeDoc("<body><div style=\"background-repeat: repeat no-repeat; "
                      "background-position: 25% bottom\">x</div></body>");
  StyleEngine engine3;
  engine3.ApplyStyles(*doc3);
  const ComputedStyle& style3 = Style(engine3, *doc3, "div");
  EXPECT_TRUE(style3.background_repeat_x);
  EXPECT_FALSE(style3.background_repeat_y);
  EXPECT_FLOAT_EQ(style3.background_position_x, 0.25F);
  EXPECT_FLOAT_EQ(style3.background_position_y, 1.0F);

  // A shorthand without keywords resets the whole family (initial: repeat
  // both axes, position left top).
  auto doc4 = MakeDoc(
      "<body><div style=\"background-repeat: no-repeat; background: url(x.png)\">y</div></body>");
  StyleEngine engine4;
  engine4.ApplyStyles(*doc4);
  const ComputedStyle& style4 = Style(engine4, *doc4, "div");
  EXPECT_TRUE(style4.background_repeat_x);
  EXPECT_TRUE(style4.background_repeat_y);
}

TEST(StyleTest, MarginShorthand)
{
  auto doc = MakeDoc("<body><div style=\"margin: 1em 2em\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& style = Style(engine, *doc, "div");
  EXPECT_FLOAT_EQ(style.margin_top.value, 16.0f);
  EXPECT_FLOAT_EQ(style.margin_bottom.value, 16.0f);
  EXPECT_FLOAT_EQ(style.margin_left.value, 32.0f);
  EXPECT_FLOAT_EQ(style.margin_right.value, 32.0f);
}

TEST(StyleTest, PaddingAndBorder)
{
  auto doc = MakeDoc("<body><div style=\"padding: 10px; border: 2px solid #000\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& style = Style(engine, *doc, "div");
  EXPECT_FLOAT_EQ(style.padding_top.value, 10.0f);
  EXPECT_FLOAT_EQ(style.padding_left.value, 10.0f);
  EXPECT_FLOAT_EQ(style.border_top.value, 2.0f);
  EXPECT_EQ(style.border_style, BorderStyle::kSolid);
  ASSERT_TRUE(style.border_color.has_value());
  EXPECT_EQ(style.border_color.value(), (css::Color{0, 0, 0, 255}));
}

// `border: none` is a shorthand: it resets width and style.  It must clear the
// UA form-control chrome (baidu.com's AI search textarea turned solid black
// because only the style was recorded and the old width survived).
TEST(StyleTest, BorderNoneClearsThePreviousBorder)
{
  auto doc = MakeDoc("<body><textarea id=\"plain\"></textarea>"
                     "<textarea id=\"bare\" style=\"border: none\"></textarea></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& plain = Style(engine, *doc, "#plain");
  EXPECT_EQ(plain.border_style, BorderStyle::kSolid); // UA control chrome
  EXPECT_FLOAT_EQ(plain.border_top.value, 1.0f);

  const ComputedStyle& bare = Style(engine, *doc, "#bare");
  EXPECT_EQ(bare.border_style, BorderStyle::kNone);
  EXPECT_FLOAT_EQ(bare.border_top.value, 0.0f);
  EXPECT_FLOAT_EQ(bare.border_left.value, 0.0f);
}

TEST(StyleTest, TextAlign)
{
  auto doc = MakeDoc("<body><p style=\"text-align: center\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "p").text_align, TextAlign::kCenter);
}

TEST(StyleTest, MediaQueryScreenApplies)
{
  auto doc = MakeDoc("<style>@media screen { p { color: rgb(1,2,3); } }</style>"
                     "<body><p>x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& style = Style(engine, *doc, "p");
  ASSERT_TRUE(style.color.has_value());
  EXPECT_EQ(style.color.value(), (css::Color{1, 2, 3, 255}));
}

TEST(StyleTest, MediaQueryPrintSkipped)
{
  auto doc = MakeDoc("<style>@media print { p { color: red; } }</style>"
                     "<body><p>x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_FALSE(Style(engine, *doc, "p").color.has_value());
}

TEST(StyleTest, MediaQueryUsesViewportWidthAndOrientation)
{
  auto doc = MakeDoc("<style>"
                     "@media (min-width: 900px) { p { color: red; } }"
                     "@media (max-width: 899px) and (orientation: portrait) { p { color: blue; } }"
                     "</style><body><p>x</p></body>");
  StyleEngine engine;
  engine.SetViewport(1024, 600);
  engine.ApplyStyles(*doc);
  ASSERT_TRUE(Style(engine, *doc, "p").color.has_value());
  EXPECT_EQ(Style(engine, *doc, "p").color.value(), (css::Color{255, 0, 0, 255}));

  engine.SetViewport(600, 800);
  engine.ApplyStyles(*doc);
  ASSERT_TRUE(Style(engine, *doc, "p").color.has_value());
  EXPECT_EQ(Style(engine, *doc, "p").color.value(), (css::Color{0, 0, 255, 255}));
}

TEST(StyleTest, ButtonUaDefaultAppearance)
{
  // WHATWG rendering §15.5.4: <button> is an inline-block with a native
  // (appearance:auto) look, centered text and a UA border/padding.
  auto doc = MakeDoc("<body><button>OK</button></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& b = Style(engine, *doc, "button");
  EXPECT_EQ(b.display, Display::kInlineBlock);
  EXPECT_EQ(b.appearance, Appearance::kAuto);
  EXPECT_EQ(b.text_align, TextAlign::kCenter);
  EXPECT_FLOAT_EQ(b.padding_left.value, 6.0f);
  EXPECT_FLOAT_EQ(b.padding_top.value, 1.0f);
  EXPECT_FLOAT_EQ(b.border_top.value, 2.0f);
  // appearance:none keeps the UA box model but drops the native look.
  auto doc2 = MakeDoc("<body><button style=\"appearance: none\">OK</button></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*doc2);
  EXPECT_EQ(Style(engine2, *doc2, "button").appearance, Appearance::kNone);
}

TEST(StyleTest, AppearanceParsesNoneAutoButton)
{
  auto doc = MakeDoc("<body>"
                     "<button id=\"a\">a</button>"
                     "<div id=\"b\" style=\"appearance: auto\">b</div>"
                     "<div id=\"c\" style=\"appearance: button\">c</div>"
                     "<div id=\"d\" style=\"appearance: checkbox\">d</div>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  // UA default for button; explicit auto on a plain div; forced button.
  EXPECT_EQ(Style(engine, *doc, "#a").appearance, Appearance::kAuto);
  EXPECT_EQ(Style(engine, *doc, "#b").appearance, Appearance::kAuto);
  EXPECT_EQ(Style(engine, *doc, "#c").appearance, Appearance::kButton);
  // Unsupported compat value: declaration ignored, initial value none.
  EXPECT_EQ(Style(engine, *doc, "#d").appearance, Appearance::kNone);
}

TEST(StyleTest, AuthorAppearanceOverridesUa)
{
  auto doc = MakeDoc("<body><button id=\"x\" style=\"appearance: none\">a</button>"
                     "<button id=\"y\" style=\"appearance: button\">b</button></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#x").appearance, Appearance::kNone);
  EXPECT_EQ(Style(engine, *doc, "#y").appearance, Appearance::kButton);
}

TEST(StyleTest, BoxSizingParses)
{
  auto doc = MakeDoc("<body>"
                     "<div id=\"a\">a</div>"
                     "<div id=\"b\" style=\"box-sizing: border-box\">b</div>"
                     "<div id=\"c\" style=\"box-sizing: content-box\">c</div>"
                     "<div id=\"d\" style=\"box-sizing: bogus\">d</div>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  // Initial value is content-box.
  EXPECT_EQ(Style(engine, *doc, "#a").box_sizing, BoxSizing::kContentBox);
  EXPECT_EQ(Style(engine, *doc, "#b").box_sizing, BoxSizing::kBorderBox);
  EXPECT_EQ(Style(engine, *doc, "#c").box_sizing, BoxSizing::kContentBox);
  // Invalid values are ignored.
  EXPECT_EQ(Style(engine, *doc, "#d").box_sizing, BoxSizing::kContentBox);
}

TEST(StyleTest, BoxSizingFromStylesheet)
{
  auto doc = MakeDoc("<html><head><style>* { box-sizing: border-box; }</style></head>"
                     "<body><div id=\"x\">x</div></body></html>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#x").box_sizing, BoxSizing::kBorderBox);
}

TEST(StyleTest, BoxSizingInheritsOnlyWhenRequested)
{
  auto doc = MakeDoc(R"HTML(
    <style>
      html { box-sizing: border-box }
      *, *:before, *:after { box-sizing: inherit }
    </style>
    <main><div><img id="avatar"></div>
      <div style="box-sizing:unset"><span id="content"></span></div>
      <div id="initial" style="box-sizing:initial"></div>
    </main>)HTML");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#avatar").box_sizing, BoxSizing::kBorderBox);
  EXPECT_EQ(Style(engine, *doc, "#content").box_sizing, BoxSizing::kContentBox);
  EXPECT_EQ(Style(engine, *doc, "#initial").box_sizing, BoxSizing::kContentBox);
}

// <pre> is defined by its whitespace handling: the UA stylesheet has to say
// `white-space: pre`.  The property itself was implemented and the declaration was
// simply missing, so every <pre> collapsed its newlines and indentation -- the
// ASCII art on miaow.com rendered as one long line.
// <center> generates a block with a text alignment hint. As an unknown
// inline it used to swallow its descendants' table formatting context.
TEST(StyleTest, CenterElementIsABlockThatCentersText)
{
  auto doc = html::Parser("<html><body><center id=\"c\"><table><tr><td id=\"d\">x</td>"
                          "</tr></table></center></body></html>")
                 .Parse();
  style::StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#c").display, Display::kBlock);
  EXPECT_EQ(Style(engine, *doc, "#c").text_align, TextAlign::kCenter);
  // text-align inherits, which is what centers the table's cell contents too.
  EXPECT_EQ(Style(engine, *doc, "#d").text_align, TextAlign::kCenter);
}

TEST(StyleTest, TableDimensionHintsUseNonzeroHtmlDimensions)
{
  auto doc = MakeDoc("<body><table width='  62.5%'><tr>"
                     "<td id=a width='120px' nowrap>A</td><td id=b width=0>B</td>"
                     "<td id=c width=-10>C</td><th id=d width='10.25%tail'>D</th>"
                     "<td id=e width='12e4'>E</td>"
                     "<td id=f width='99999999999999999999'>F</td></tr></table></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const auto& table = Style(engine, *doc, "table");
  ASSERT_TRUE(table.width);
  EXPECT_TRUE(table.width->percent);
  EXPECT_FLOAT_EQ(table.width->value, 62.5f);
  const auto& a = Style(engine, *doc, "#a");
  ASSERT_TRUE(a.width);
  EXPECT_FALSE(a.width->percent);
  EXPECT_FLOAT_EQ(a.width->value, 120);
  EXPECT_EQ(a.white_space, WhiteSpace::kNowrap);
  EXPECT_FALSE(Style(engine, *doc, "#b").width);
  EXPECT_FALSE(Style(engine, *doc, "#c").width);
  const auto& d = Style(engine, *doc, "#d");
  ASSERT_TRUE(d.width);
  EXPECT_TRUE(d.width->percent);
  EXPECT_FLOAT_EQ(d.width->value, 10.25f);
  const auto& e = Style(engine, *doc, "#e");
  ASSERT_TRUE(e.width);
  EXPECT_FLOAT_EQ(e.width->value, 12);
  EXPECT_FALSE(Style(engine, *doc, "#f").width);
}

TEST(StyleTest, CssWidthsAndWhitespaceOverrideTableHints)
{
  auto doc = MakeDoc("<body><table width=200 style='width:auto'><tr>"
                     "<td id=a width='33%' style='width:initial'>A</td>"
                     "<td id=b width=23 nowrap style='width:42px;white-space:normal'>B</td>"
                     "</tr></table></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_FALSE(Style(engine, *doc, "table").width);
  EXPECT_FALSE(Style(engine, *doc, "#a").width);
  const auto& b = Style(engine, *doc, "#b");
  ASSERT_TRUE(b.width);
  EXPECT_FLOAT_EQ(b.width->value, 42);
  EXPECT_EQ(b.white_space, WhiteSpace::kNormal);
}

TEST(StyleTest, PreElementPreservesWhitespaceByDefault)
{
  auto doc = html::Parser("<html><body><pre id=\"p\">a\n  b</pre>"
                          "<code id=\"c\">x</code></body></html>")
                 .Parse();
  style::StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#p").white_space, WhiteSpace::kPre);
  // Monospace stays, and the browser-standard block margins apply.
  EXPECT_EQ(Style(engine, *doc, "#p").font_family, Style(engine, *doc, "#c").font_family);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#p").margin_top.value, 16.0f); // 1em of 16px
  // A plain <code> is inline and keeps normal whitespace handling.
  EXPECT_EQ(Style(engine, *doc, "#c").white_space, WhiteSpace::kNormal);
}

TEST(StyleTest, WhiteSpaceParses)
{
  auto doc = MakeDoc("<body>"
                     "<div id=\"a\">a</div>"
                     "<div id=\"b\" style=\"white-space: nowrap\">b</div>"
                     "<div id=\"c\" style=\"white-space: pre\">c</div>"
                     "<div id=\"d\" style=\"white-space: pre-wrap\">d</div>"
                     "<div id=\"e\" style=\"white-space: bogus\">e</div>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#a").white_space, WhiteSpace::kNormal);
  EXPECT_EQ(Style(engine, *doc, "#b").white_space, WhiteSpace::kNowrap);
  EXPECT_EQ(Style(engine, *doc, "#c").white_space, WhiteSpace::kPre);
  EXPECT_EQ(Style(engine, *doc, "#d").white_space, WhiteSpace::kPreWrap);
  EXPECT_EQ(Style(engine, *doc, "#e").white_space, WhiteSpace::kNormal);
}

TEST(StyleTest, WhiteSpaceInherits)
{
  auto doc = MakeDoc("<html><head><style>#p { white-space: nowrap; }</style></head>"
                     "<body><div id=\"p\"><span id=\"c\">child</span></div></body></html>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#c").white_space, WhiteSpace::kNowrap);
}

TEST(StyleTest, OverflowParses)
{
  auto doc = MakeDoc("<body>"
                     "<div id=\"a\">a</div>"
                     "<div id=\"b\" style=\"overflow: hidden\">b</div>"
                     "<div id=\"c\" style=\"overflow: auto\">c</div>"
                     "<div id=\"d\" style=\"overflow: scroll\">d</div>"
                     "<div id=\"e\" style=\"overflow: bogus\">e</div>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#a").overflow, Overflow::kVisible);
  EXPECT_EQ(Style(engine, *doc, "#b").overflow, Overflow::kHidden);
  EXPECT_EQ(Style(engine, *doc, "#c").overflow, Overflow::kAuto);
  EXPECT_EQ(Style(engine, *doc, "#d").overflow, Overflow::kScroll);
  EXPECT_EQ(Style(engine, *doc, "#e").overflow, Overflow::kVisible);
}

TEST(StyleTest, RootPseudoClassMatchesDocumentElement)
{
  auto doc = MakeDoc("<style>:root { background-color: rgb(1, 2, 3); }</style>"
                     "<body><p>x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  // The <html> element (document element) matches :root; <p> does not.
  ASSERT_TRUE(Style(engine, *doc, "html").background_color.has_value());
  EXPECT_EQ(Style(engine, *doc, "html").background_color.value(), (css::Color{1, 2, 3, 255}));
  EXPECT_FALSE(Style(engine, *doc, "p").background_color.has_value());
}

// Custom properties are inherited through a copy-on-write set.  Sites that
// define their design tokens as root variables (bilibili.com: 957 of them) used
// to pay for a deep copy per element -- measured ~105 KiB per element, half a
// gigabyte on the home page.  The storage must be shared while nothing is
// written, and a local declaration must not leak to the parent or to siblings.
TEST(StyleTest, CustomPropertiesAreSharedUntilWritten)
{
  auto doc = MakeDoc("<style>:root { --bg: #123456 }"
                     ".a { --local: red }</style>"
                     "<body><p id=\"one\">1</p><p id=\"two\">2</p>"
                     "<p id=\"three\" style=\"--child: blue\">3</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& root = Style(engine, *doc, "#one");
  const ComputedStyle& sibling = Style(engine, *doc, "#two");
  // Two inheriting elements with no local variables share one map.
  EXPECT_TRUE(root.custom_properties.SharesStorageWith(sibling.custom_properties));

  const ComputedStyle& child = Style(engine, *doc, "#three");
  // The child declared --child, so it owns a map of its own that still has the
  // inherited value...
  EXPECT_FALSE(child.custom_properties.SharesStorageWith(root.custom_properties));
  EXPECT_EQ(*child.custom_properties.Find("--bg"), "#123456");
  EXPECT_EQ(*child.custom_properties.Find("--child"), "blue");
  // ...and the parent never sees the child's variable.
  EXPECT_EQ(root.custom_properties.Find("--child"), nullptr);
  // Equality compares contents, not pointers: the restyle comparison depends
  // on it.
  CustomProperties copy = root.custom_properties;
  EXPECT_TRUE(copy == root.custom_properties);
  copy.Set("--extra", "1px");
  EXPECT_FALSE(copy == root.custom_properties);
}

TEST(StyleTest, CustomPropertiesDefineAndInherit)
{
  auto doc = MakeDoc("<style>:root { --bg: #123456; --text: rgb(10, 20, 30); }</style>"
                     "<body><p style=\"background: var(--bg); color: var(--text)\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& root = Style(engine, *doc, "html");
  ASSERT_NE(root.custom_properties.Find("--bg"), nullptr);
  EXPECT_EQ(*root.custom_properties.Find("--bg"), "#123456");

  const ComputedStyle& p = Style(engine, *doc, "p");
  // Custom properties inherit from :root.
  EXPECT_EQ(*p.custom_properties.Find("--bg"), "#123456");
  EXPECT_EQ(*p.custom_properties.Find("--text"), "rgb(10, 20, 30)");
  // var() in a used property resolves to the inherited value.
  ASSERT_TRUE(p.background_color.has_value());
  EXPECT_EQ(p.background_color.value(), (css::Color{0x12, 0x34, 0x56, 255}));
  ASSERT_TRUE(p.color.has_value());
  EXPECT_EQ(p.color.value(), (css::Color{10, 20, 30, 255}));
}

TEST(StyleTest, VarFallbackUsedWhenUndefined)
{
  auto doc = MakeDoc("<body><p style=\"color: var(--missing, rgb(1, 2, 3))\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& p = Style(engine, *doc, "p");
  ASSERT_TRUE(p.color.has_value());
  EXPECT_EQ(p.color.value(), (css::Color{1, 2, 3, 255}));
}

TEST(StyleTest, UnresolvedVarDropsDeclaration)
{
  auto doc =
      MakeDoc("<body><p style=\"color: var(--missing); background-color: red\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& p = Style(engine, *doc, "p");
  // The unresolved var() declaration is invalid at computed-value time; the
  // unrelated declaration still applies.
  EXPECT_FALSE(p.color.has_value());
  ASSERT_TRUE(p.background_color.has_value());
  EXPECT_EQ(p.background_color.value(), (css::Color{255, 0, 0, 255}));
}

TEST(StyleTest, ElementCustomPropertyOverridesInherited)
{
  auto doc = MakeDoc("<style>:root { --c: red; } p { --c: blue; }</style>"
                     "<body><p style=\"color: var(--c)\">x</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& p = Style(engine, *doc, "p");
  EXPECT_EQ(*p.custom_properties.Find("--c"), "blue");
  ASSERT_TRUE(p.color.has_value());
  EXPECT_EQ(p.color.value(), (css::Color{0, 0, 255, 255}));
}

TEST(StyleTest, LogicalPropertiesAliases)
{
  auto doc = MakeDoc("<style>.box { inline-size: 200px; min-block-size: 40px; "
                     "margin-inline: auto; padding-block: 8px 12px; "
                     "max-inline-size: 300px; }</style>"
                     "<body><div class=\"box\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& box = Style(engine, *doc, ".box");
  ASSERT_TRUE(box.width.has_value());
  EXPECT_FLOAT_EQ(box.width.value().value, 200.0f);
  ASSERT_TRUE(box.min_height.has_value());
  EXPECT_FLOAT_EQ(box.min_height.value().value, 40.0f);
  ASSERT_TRUE(box.max_width.has_value());
  EXPECT_FLOAT_EQ(box.max_width.value().value, 300.0f);
  EXPECT_TRUE(box.margin_left_auto);
  EXPECT_TRUE(box.margin_right_auto);
  EXPECT_FLOAT_EQ(box.padding_top.value, 8.0f);
  EXPECT_FLOAT_EQ(box.padding_bottom.value, 12.0f);
}

TEST(StyleTest, LogicalBlockSizeAndBorderEnd)
{
  auto doc = MakeDoc("<style>.line { block-size: 12px; border-block-end: 1px solid #000; "
                     "margin-block-end: 5px; padding-block-start: 3px; }</style>"
                     "<body><div class=\"line\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& line = Style(engine, *doc, ".line");
  ASSERT_TRUE(line.height.has_value());
  EXPECT_FLOAT_EQ(line.height.value().value, 12.0f);
  EXPECT_FLOAT_EQ(line.border_bottom.value, 1.0f);
  EXPECT_EQ(line.border_style, BorderStyle::kSolid);
  EXPECT_FLOAT_EQ(line.margin_bottom.value, 5.0f);
  EXPECT_FLOAT_EQ(line.padding_top.value, 3.0f);
}

TEST(StyleTest, PlaceItemsAliasesAlignItems)
{
  auto doc = MakeDoc("<body><div style=\"display: grid; place-items: center\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_EQ(Style(engine, *doc, "div").align_items, AlignItems::kCenter);
}

TEST(StyleTest, LogicalAndPhysicalCascadeTogether)
{
  // width and inline-size target the same physical property; the later rule
  // wins regardless of which spelling it uses.
  auto doc = MakeDoc("<style>.a { width: 100px; } .b { inline-size: 200px; }</style>"
                     "<body><div class=\"a b\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& div = Style(engine, *doc, "div");
  ASSERT_TRUE(div.width.has_value());
  EXPECT_FLOAT_EQ(div.width.value().value, 200.0f);
}
TEST(StyleTest, ViewportUnitsResolveAgainstEngineViewport)
{
  // Default viewport is 800x600 (the engine's documented viewport).
  auto doc = MakeDoc("<body><div style=\"width: 50vw; height: 25vh\">x</div>"
                     "<p style=\"width: 10vmin\">y</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& div = Style(engine, *doc, "div");
  ASSERT_TRUE(div.width.has_value());
  EXPECT_FLOAT_EQ(div.width.value().value, 400.0f); // 50vw = 400
  ASSERT_TRUE(div.height.has_value());
  EXPECT_FLOAT_EQ(div.height.value().value, 150.0f); // 25vh = 150
  const ComputedStyle& p = Style(engine, *doc, "p");
  ASSERT_TRUE(p.width.has_value());
  EXPECT_FLOAT_EQ(p.width.value().value, 60.0f); // 10vmin = min(800,600)*0.1
}

TEST(StyleTest, FontShorthandExpands)
{
  // CSS Fonts 4 §6: `font: 13px/23px Arial, sans-serif` sets size, line-height
  // and family (and resets style/weight to normal).  Baidu's `.c-font-normal`
  // utility class is exactly this declaration; ignoring the shorthand left the
  // top navigation at the inherited 12px instead of 13px/23px.
  auto doc = MakeDoc("<style>#a { font: 13px/23px Arial, sans-serif; }"
                     "#b { font: italic bold 2em/1.5 \"Times New Roman\", serif; }"
                     "#c { font-size: 10px; font: 20px monospace; }"
                     "#d { font: inherit; }"
                     "#e { font: menu; }</style>"
                     "<body><div id=a>a</div><div id=b>b</div><div id=c>c</div>"
                     "<div id=d>d</div><div id=e>e</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& a = Style(engine, *doc, "#a");
  EXPECT_FLOAT_EQ(a.font_size, 13.0f);
  EXPECT_FLOAT_EQ(a.line_height, 23.0f);
  EXPECT_EQ(a.font_family, "Arial, sans-serif");
  EXPECT_EQ(a.font_weight, 400);
  EXPECT_FALSE(a.font_italic);

  const ComputedStyle& b = Style(engine, *doc, "#b");
  EXPECT_FLOAT_EQ(b.font_size, 32.0f) << "2em of the inherited 16px";
  EXPECT_FLOAT_EQ(b.line_height, 48.0f) << "unitless 1.5 x font size";
  EXPECT_TRUE(b.font_italic);
  EXPECT_EQ(b.font_weight, 700);
  EXPECT_EQ(b.font_family, "\"Times New Roman\", serif");

  // The shorthand overrides an earlier longhand of the same specificity.
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#c").font_size, 20.0f);

  // CSS-wide keywords expand to every longhand.
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#d").font_size, 16.0f);

  // System font keywords are not modelled: the declaration is ignored.
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#e").font_size, 16.0f);
}

TEST(StyleTest, CalcFunctionParses)
{
  auto doc = MakeDoc("<body><div style=\"width: calc(100% - 32px)\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& div = Style(engine, *doc, "div");
  ASSERT_TRUE(div.width.has_value());
  const SizeSpec& w = div.width.value();
  EXPECT_TRUE(w.is_calc);
  EXPECT_FLOAT_EQ(w.calc.percent, 100.0f);
  EXPECT_FLOAT_EQ(w.calc.offset, -32.0f);
}

TEST(StyleTest, MinMaxClampParse)
{
  auto doc = MakeDoc("<style>#a { width: min(1200px, calc(100% - 32px)); }"
                     "#b { width: max(200px, 50%); }"
                     "#c { width: clamp(10px, 5vw, 100px); }</style>"
                     "<body><div id=\"a\">x</div><div id=\"b\">y</div>"
                     "<div id=\"c\">z</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& a = Style(engine, *doc, "#a");
  ASSERT_TRUE(a.width.has_value());
  EXPECT_TRUE(a.width.value().is_extremum);
  EXPECT_FALSE(a.width.value().extremum_is_max);
  ASSERT_EQ(a.width.value().extremum_args.size(), 2u);
  EXPECT_FLOAT_EQ(a.width.value().extremum_args[0].offset, 1200.0f);
  EXPECT_FLOAT_EQ(a.width.value().extremum_args[1].percent, 100.0f);
  EXPECT_FLOAT_EQ(a.width.value().extremum_args[1].offset, -32.0f);

  const ComputedStyle& b = Style(engine, *doc, "#b");
  ASSERT_TRUE(b.width.has_value());
  EXPECT_TRUE(b.width.value().is_extremum);
  EXPECT_TRUE(b.width.value().extremum_is_max);

  const ComputedStyle& c = Style(engine, *doc, "#c");
  ASSERT_TRUE(c.width.has_value());
  EXPECT_TRUE(c.width.value().is_clamp);
  ASSERT_EQ(c.width.value().extremum_args.size(), 3u);
}

TEST(StyleTest, NestedMinMaxClampInsideCalc)
{
  // CSS Values 4 §10.6: min()/max()/clamp() may nest inside each other and
  // inside calc().  Baidu's home page sizes its hot-search block with
  // min(151px, max(calc(27vh - 123px), 79px)) and the search area with
  // calc(76px + min(max(3vh, 18.5px), 50.5px)); both used to be dropped,
  // leaving margin-top at 0.
  auto doc = MakeDoc("<style>#a { margin-top: min(151px, max(calc(27vh - 123px), 79px)); }"
                     "#b { width: calc(76px + min(max(3vh, 18.5px), 50.5px)); }"
                     "#c { height: max(10px, min(50px, 30px)); }</style>"
                     "<body><div id=a>a</div><div id=b>b</div><div id=c>c</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  // 27vh = 162px at the 600px default viewport height: max(39, 79) then min(151, 79).
  const ComputedStyle& a = Style(engine, *doc, "#a");
  ASSERT_TRUE(a.margin_top.is_extremum);
  ASSERT_EQ(a.margin_top.extremum_args.size(), 2u);
  EXPECT_FLOAT_EQ(a.margin_top.extremum_args[0].offset, 151.0f);
  EXPECT_FLOAT_EQ(a.margin_top.extremum_args[1].offset, 79.0f);

  // 3vh = 18px: max(18, 18.5) then min(18.5, 50.5), plus 76px.
  const ComputedStyle& b = Style(engine, *doc, "#b");
  ASSERT_TRUE(b.width.has_value());
  EXPECT_TRUE(b.width.value().is_calc);
  EXPECT_FLOAT_EQ(b.width.value().calc.offset, 94.5f);

  // max(10px, min(50px, 30px)) = 30px.
  const ComputedStyle& c = Style(engine, *doc, "#c");
  ASSERT_TRUE(c.height.has_value());
  ASSERT_TRUE(c.height.value().is_extremum);
  ASSERT_EQ(c.height.value().extremum_args.size(), 2u);
  EXPECT_FLOAT_EQ(c.height.value().extremum_args[0].offset, 10.0f);
  EXPECT_FLOAT_EQ(c.height.value().extremum_args[1].offset, 30.0f);
}

TEST(StyleTest, ClampFontSize)
{
  // clamp(2rem, 5vw, 3.5rem): 2rem=32, 5vw=40, 3.5rem=56 at the default
  // 16px root font size and 800px viewport.
  auto doc = MakeDoc("<body><div style=\"font-size: clamp(2rem, 5vw, 3.5rem)\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_FLOAT_EQ(Style(engine, *doc, "div").font_size, 40.0f);
}

TEST(StyleTest, VarInsideCalcResolves)
{
  auto doc = MakeDoc("<style>:root { --gutter: 20px; }</style>"
                     "<body><div style=\"width: calc(100% - var(--gutter))\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& div = Style(engine, *doc, "div");
  ASSERT_TRUE(div.width.has_value());
  EXPECT_TRUE(div.width.value().is_calc);
  EXPECT_FLOAT_EQ(div.width.value().calc.percent, 100.0f);
  EXPECT_FLOAT_EQ(div.width.value().calc.offset, -20.0f);
}

TEST(StyleTest, CalcMultiplicationAndDivision)
{
  // CSS Values 4 §10.5: `*` needs at least one number operand, `/` a nonzero
  // number.  Real pages compute heights as calc(2 * var(--line-height)); the
  // parser used to reject the expression, zeroing the height.
  auto doc = MakeDoc("<style>:root { --lh: 22px; }"
                     "#a { width: calc(2 * 50px); }"
                     "#b { width: calc(100% / 4); }"
                     "#c { height: calc(2 * var(--lh)); }"
                     "#d { height: calc(var(--lh) * 2 + 4px); }"
                     "#e { width: calc(50% * 2); }"
                     "#f { width: calc(3 * (10px + 20px)); }"
                     "#g { width: calc(10px * 10px); }"
                     "#h { width: calc(100% / 0); }"
                     "</style>"
                     "<body><div id=a>a</div><div id=b>b</div><div id=c>c</div><div id=d>d</div>"
                     "<div id=e>e</div><div id=f>f</div><div id=g>g</div><div id=h>h</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& a = Style(engine, *doc, "#a");
  ASSERT_TRUE(a.width.has_value());
  EXPECT_TRUE(a.width.value().is_calc);
  EXPECT_FLOAT_EQ(a.width.value().calc.offset, 100.0f);

  const ComputedStyle& b = Style(engine, *doc, "#b");
  ASSERT_TRUE(b.width.has_value());
  EXPECT_FLOAT_EQ(b.width.value().calc.percent, 25.0f);

  const ComputedStyle& c = Style(engine, *doc, "#c");
  ASSERT_TRUE(c.height.has_value());
  EXPECT_FLOAT_EQ(c.height.value().calc.offset, 44.0f);

  const ComputedStyle& d = Style(engine, *doc, "#d");
  ASSERT_TRUE(d.height.has_value());
  EXPECT_FLOAT_EQ(d.height.value().calc.offset, 48.0f);

  const ComputedStyle& e = Style(engine, *doc, "#e");
  ASSERT_TRUE(e.width.has_value());
  EXPECT_FLOAT_EQ(e.width.value().calc.percent, 100.0f);

  const ComputedStyle& f = Style(engine, *doc, "#f");
  ASSERT_TRUE(f.width.has_value());
  EXPECT_FLOAT_EQ(f.width.value().calc.offset, 90.0f);

  // length * length and division by zero are invalid: the declaration is
  // dropped (no width).
  EXPECT_FALSE(Style(engine, *doc, "#g").width.has_value());
  EXPECT_FALSE(Style(engine, *doc, "#h").width.has_value());
}

TEST(StyleTest, WebkitBoxLegacyDisplayAndProperties)
{
  // The legacy 2009 flex container: display:-webkit-box is a block-level flex
  // container; -webkit-box-orient/-flex/-pack/-align/-ordinal-group map onto
  // the modern properties (the compatibility mapping Blink carried).
  auto doc = MakeDoc(
      "<style>"
      "#a { display: -webkit-box; -webkit-box-orient: vertical; -webkit-box-flex: 2;"
      "     -webkit-box-pack: center; -webkit-box-align: end; -webkit-box-ordinal-group: 3; }"
      "#b { display: -webkit-inline-box; }"
      "</style>"
      "<body><div id=a>a</div><span id=b>b</span></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& a = Style(engine, *doc, "#a");
  EXPECT_EQ(a.display, Display::kFlex);
  EXPECT_EQ(a.flex_direction, FlexDirection::kColumn);
  EXPECT_FLOAT_EQ(a.flex_grow, 2.0f);
  EXPECT_EQ(a.justify_content, JustifyContent::kCenter);
  EXPECT_EQ(a.align_items, AlignItems::kFlexEnd);
  EXPECT_EQ(a.order, 3);

  EXPECT_EQ(Style(engine, *doc, "#b").display, Display::kInlineFlex);
}

TEST(StyleTest, ModernFlexWinsOverLegacyBox)
{
  // An explicit modern declaration wins when both are present.
  auto doc = MakeDoc("<style>#a { display: -webkit-box; -webkit-box-orient: vertical;"
                     "           flex-direction: row; -webkit-box-flex: 2; flex-grow: 1; }"
                     "</style><body><div id=a>a</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& a = Style(engine, *doc, "#a");
  EXPECT_EQ(a.flex_direction, FlexDirection::kRow);
  EXPECT_FLOAT_EQ(a.flex_grow, 1.0f);
}

TEST(StyleTest, VisibilityParsesAndInherits)
{
  // CSS 2.2 §11.2: visibility is inherited; a hidden container hides its
  // subtree unless a descendant declares visible again.
  auto doc = MakeDoc("<style>#hide { visibility: hidden; } #show { visibility: visible; }"
                     "#collapse { visibility: collapse; }</style>"
                     "<body><div id=hide><span id=inherit>x</span><span id=show>y</span></div>"
                     "<div id=collapse>z</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_EQ(Style(engine, *doc, "#hide").visibility, Visibility::kHidden);
  EXPECT_EQ(Style(engine, *doc, "#inherit").visibility, Visibility::kHidden);
  EXPECT_EQ(Style(engine, *doc, "#show").visibility, Visibility::kVisible);
  // collapse behaves as hidden on non-table boxes.
  EXPECT_EQ(Style(engine, *doc, "#collapse").visibility, Visibility::kHidden);
  EXPECT_EQ(Style(engine, *doc, "body").visibility, Visibility::kVisible);
}

TEST(StyleTest, GridGapAliases)
{
  // grid-gap / grid-row-gap / grid-column-gap alias gap / row-gap /
  // column-gap (CSS Box Alignment 3 §8).  bilibili's feed grid uses grid-gap.
  auto doc = MakeDoc("<style>#a { grid-gap: 20px 12px; } #b { grid-row-gap: 5px; }"
                     "#c { grid-column-gap: 7px; }"
                     "#d { grid-gap: 20px; gap: 4px; }</style>"
                     "<body><div id=a>a</div><div id=b>b</div><div id=c>c</div>"
                     "<div id=d>d</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  EXPECT_FLOAT_EQ(Style(engine, *doc, "#a").row_gap, 20.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#a").column_gap, 12.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#b").row_gap, 5.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#c").column_gap, 7.0f);
  // The modern shorthand wins over the legacy alias.
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#d").row_gap, 4.0f);
  EXPECT_FLOAT_EQ(Style(engine, *doc, "#d").column_gap, 4.0f);
}

TEST(StyleTest, AspectRatioParses)
{
  auto doc = MakeDoc("<body><div id=\"a\" style=\"aspect-ratio: 1\">x</div>"
                     "<div id=\"b\" style=\"aspect-ratio: 16 / 9\">y</div>"
                     "<div id=\"c\" style=\"aspect-ratio: 4/3\">z</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& a = Style(engine, *doc, "#a");
  ASSERT_TRUE(a.aspect_ratio.has_value());
  EXPECT_FLOAT_EQ(a.aspect_ratio.value(), 1.0f);
  const ComputedStyle& b = Style(engine, *doc, "#b");
  ASSERT_TRUE(b.aspect_ratio.has_value());
  EXPECT_NEAR(b.aspect_ratio.value(), 16.0f / 9.0f, 1e-5f);
  const ComputedStyle& c = Style(engine, *doc, "#c");
  ASSERT_TRUE(c.aspect_ratio.has_value());
  EXPECT_NEAR(c.aspect_ratio.value(), 4.0f / 3.0f, 1e-5f);
}

TEST(StyleTest, BorderRadiusParses)
{
  auto doc = MakeDoc("<body><div id=\"a\" style=\"border-radius: 14px\">x</div>"
                     "<div id=\"b\" style=\"border-radius: 50%\">y</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& a = Style(engine, *doc, "#a");
  ASSERT_TRUE(a.border_radius.has_value());
  EXPECT_FLOAT_EQ(a.border_radius.value().value, 14.0f);
  EXPECT_FALSE(a.border_radius.value().percent);

  const ComputedStyle& b = Style(engine, *doc, "#b");
  ASSERT_TRUE(b.border_radius.has_value());
  EXPECT_TRUE(b.border_radius.value().percent);
  EXPECT_FLOAT_EQ(b.border_radius.value().value, 50.0f);
}

TEST(StyleTest, BoxShadowParses)
{
  // CSS Backgrounds 3 §7.2.1: `none | <shadow>#`, where a shadow is
  // `[<length>{2,4} <color>?]` (the color may come first).
  auto doc = MakeDoc("<style>#a { box-shadow: 0 2px 10px rgba(0, 0, 0, 0.1); }"
                     "#b { color: rgb(255, 0, 0); box-shadow: 1px 1px; }"
                     "#c { box-shadow: 1px 2px 3px 4px blue, 5px 6px red; }"
                     "#d { box-shadow: none; }"
                     "#e { box-shadow: 0 0 inset black; }"
                     "#f { box-shadow: 10% 10px black; }"
                     "#g { box-shadow: 0 2px -1px black; }"
                     "#h { box-shadow: 0 1em 2rem #00ff00; }</style>"
                     "<body><div id=a>a</div><div id=b>b</div><div id=c>c</div><div id=d>d</div>"
                     "<div id=e>e</div><div id=f>f</div><div id=g>g</div><div id=h>h</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& a = Style(engine, *doc, "#a");
  ASSERT_EQ(a.box_shadows.size(), 1u);
  EXPECT_FLOAT_EQ(a.box_shadows[0].offset_x, 0.0f);
  EXPECT_FLOAT_EQ(a.box_shadows[0].offset_y, 2.0f);
  EXPECT_FLOAT_EQ(a.box_shadows[0].blur, 10.0f);
  EXPECT_FLOAT_EQ(a.box_shadows[0].spread, 0.0f);
  EXPECT_EQ(a.box_shadows[0].color, (css::Color{0, 0, 0, 26}));

  // Missing color = currentColor; missing blur/spread = 0.
  const ComputedStyle& b = Style(engine, *doc, "#b");
  ASSERT_EQ(b.box_shadows.size(), 1u);
  EXPECT_FLOAT_EQ(b.box_shadows[0].offset_x, 1.0f);
  EXPECT_FLOAT_EQ(b.box_shadows[0].offset_y, 1.0f);
  EXPECT_FLOAT_EQ(b.box_shadows[0].blur, 0.0f);
  EXPECT_EQ(b.box_shadows[0].color, (css::Color{255, 0, 0, 255}));

  // Declaration order is kept (the first shadow paints on top).
  const ComputedStyle& c = Style(engine, *doc, "#c");
  ASSERT_EQ(c.box_shadows.size(), 2u);
  EXPECT_FLOAT_EQ(c.box_shadows[0].blur, 3.0f);
  EXPECT_FLOAT_EQ(c.box_shadows[0].spread, 4.0f);
  EXPECT_EQ(c.box_shadows[0].color, (css::Color{0, 0, 255, 255}));
  EXPECT_FLOAT_EQ(c.box_shadows[1].offset_x, 5.0f);
  EXPECT_FLOAT_EQ(c.box_shadows[1].offset_y, 6.0f);

  EXPECT_TRUE(Style(engine, *doc, "#d").box_shadows.empty());
  // Unsupported/invalid values are ignored like any invalid declaration:
  // inset (not modelled), percentage lengths and a negative blur.
  EXPECT_TRUE(Style(engine, *doc, "#e").box_shadows.empty());
  EXPECT_TRUE(Style(engine, *doc, "#f").box_shadows.empty());
  EXPECT_TRUE(Style(engine, *doc, "#g").box_shadows.empty());

  // Font-relative lengths resolve against the element's font size.
  const ComputedStyle& h = Style(engine, *doc, "#h");
  ASSERT_EQ(h.box_shadows.size(), 1u);
  EXPECT_FLOAT_EQ(h.box_shadows[0].offset_y, 16.0f);
  EXPECT_FLOAT_EQ(h.box_shadows[0].blur, 32.0f);
}

TEST(StyleTest, LinkPseudoClassOverridesUaUnderline)
{
  // UA styles <a> with an underline; author a:link { text-decoration: none }
  // must override it (a:link has higher specificity than the bare type
  // selector, and :link matches an <a> that has an href).
  auto doc = MakeDoc("<body><style>a:link { text-decoration: none; }</style>"
                     "<a href=\"https://example.com/\">x</a><a>y</a></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const std::vector<dom::Element*> as = dom::QuerySelectorAll(*doc, "a");
  ASSERT_EQ(as.size(), 2u);
  EXPECT_FALSE(engine.StyleFor(*as[0]).text_decoration_underline);
  EXPECT_TRUE(engine.StyleFor(*as[1]).text_decoration_underline);
}

TEST(StyleTest, HoverPseudoClassChangesColor)
{
  auto doc = MakeDoc("<body><style>a:hover { color: red; }</style>"
                     "<a href=\"https://example.com/\">x</a></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  dom::Element* a = dom::QuerySelector(*doc, "a");
  ASSERT_NE(a, nullptr);
  const css::Color red(255, 0, 0, 255);

  // Not hovered: the author a:hover rule does not apply (UA blue remains).
  EXPECT_NE(engine.StyleFor(*a).color, red);

  engine.SetHoveredElement(a);
  engine.ApplyStyles(*doc);
  EXPECT_EQ(engine.StyleFor(*a).color, red);
}

TEST(StyleTest, HiddenInputIsDisplayNone)
{
  auto doc = MakeDoc("<body><input type=\"hidden\" name=\"ie\" value=\"utf-8\">"
                     "<input id=\"kw\" type=\"text\"></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const std::vector<dom::Element*> inputs = dom::QuerySelectorAll(*doc, "input");
  ASSERT_EQ(inputs.size(), 2u);
  EXPECT_EQ(engine.StyleFor(*inputs[0]).display, Display::kNone);
  EXPECT_EQ(engine.StyleFor(*inputs[1]).display, Display::kInlineBlock);

  // The UA rule is !important, as in the live spec (`input[type=hidden i] {
  // display: none !important }`): an author `input { display: ... }` rule must
  // not resurrect the control.
  auto doc2 = MakeDoc(
      "<style>input { display: block; }</style><body><input id=\"h\" type=\"hidden\"></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*doc2);
  EXPECT_EQ(Style(engine2, *doc2, "#h").display, Display::kNone);
}

TEST(StyleTest, FormControlUaDisplayIsInlineBlock)
{
  // §15.3.10: `input, button { display: inline-block }`.  §15.5 renders a
  // <select> as an 'inline-block' box, and Blink's UA sheet gives
  // input/textarea/select/button the same display, so a <textarea>'s computed
  // display is inline-block too.  All four used to compute to `inline`, which
  // made getComputedStyle agree with no other engine.
  auto doc = MakeDoc("<body><input id=\"t\" type=\"text\"><select id=\"s\"><option>a</option>"
                     "</select><textarea id=\"a\"></textarea><button id=\"b\">b</button></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#t").display, Display::kInlineBlock);
  EXPECT_EQ(Style(engine, *doc, "#s").display, Display::kInlineBlock);
  EXPECT_EQ(Style(engine, *doc, "#a").display, Display::kInlineBlock);
  EXPECT_EQ(Style(engine, *doc, "#b").display, Display::kInlineBlock);
}

TEST(StyleTest, FormControlUaTextProperties)
{
  // §15.3.10: `input, select, textarea { text-align: initial }` resets what
  // the control would otherwise inherit; the button states of <input> (and
  // <button>) are centered; <textarea> is white-space:pre-wrap.
  auto doc =
      MakeDoc("<body><div style=\"text-align: right\"><input id=\"t\" type=\"text\">"
              "<input id=\"sub\" type=\"submit\"><select id=\"sel\"><option>a</option></select>"
              "<textarea id=\"ta\"></textarea><button id=\"btn\">b</button></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#t").text_align, TextAlign::kLeft);
  EXPECT_EQ(Style(engine, *doc, "#sub").text_align, TextAlign::kCenter);
  EXPECT_EQ(Style(engine, *doc, "#sel").text_align, TextAlign::kLeft);
  EXPECT_EQ(Style(engine, *doc, "#ta").text_align, TextAlign::kLeft);
  EXPECT_EQ(Style(engine, *doc, "#btn").text_align, TextAlign::kCenter);
  EXPECT_EQ(Style(engine, *doc, "#ta").white_space, WhiteSpace::kPreWrap);
  // Every control declares appearance:auto now; only <button> is painted
  // natively (the other controls' native painting is Wave 2).
  EXPECT_EQ(Style(engine, *doc, "#t").appearance, Appearance::kAuto);
  EXPECT_EQ(Style(engine, *doc, "#sel").appearance, Appearance::kAuto);
  EXPECT_EQ(Style(engine, *doc, "#ta").appearance, Appearance::kAuto);
}

TEST(StyleTest, FormControlUaBoxSizing)
{
  // §15.3.10: controls carrying widget chrome are border-box so a specified
  // width includes the border; a text field keeps the initial content-box.
  auto doc = MakeDoc("<body><input id=\"c\" type=\"checkbox\"><input id=\"r\" type=\"radio\">"
                     "<input id=\"sub\" type=\"submit\"><input id=\"rst\" type=\"reset\">"
                     "<input id=\"btn\" type=\"button\"><input id=\"col\" type=\"color\">"
                     "<input id=\"sea\" type=\"search\"><input id=\"t\" type=\"text\">"
                     "<select id=\"sel\"><option>a</option></select>"
                     "<button id=\"b\">b</button></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  for (const char* id : {"#c", "#r", "#sub", "#rst", "#btn", "#col", "#sea", "#sel", "#b"}) {
    EXPECT_EQ(Style(engine, *doc, id).box_sizing, BoxSizing::kBorderBox) << id;
  }
  EXPECT_EQ(Style(engine, *doc, "#t").box_sizing, BoxSizing::kContentBox);
}

TEST(StyleTest, HiddenAttributeHidesAnyElement)
{
  // §15.3.1: the hidden attribute is a presentational hint setting
  // display:none on any element -- including the ones the UA sheet gives a box
  // to, which used to stay visible (<div hidden> rendered in full).
  auto doc = MakeDoc("<body><div id=\"d\" hidden>x</div>"
                     "<span id=\"s\" hidden=\"hidden\">y</span>"
                     "<table id=\"t\" hidden><tr><td>z</td></tr></table>"
                     "<input id=\"i\" hidden><div id=\"visible\" hidden style=\"display: block\">v"
                     "</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#d").display, Display::kNone);
  EXPECT_EQ(Style(engine, *doc, "#s").display, Display::kNone);
  EXPECT_EQ(Style(engine, *doc, "#t").display, Display::kNone);
  EXPECT_EQ(Style(engine, *doc, "#i").display, Display::kNone);
  // The style attribute counts as an author declaration, and the hint sits
  // below the author origin: it does not apply.
  EXPECT_EQ(Style(engine, *doc, "#visible").display, Display::kBlock);
}

TEST(StyleTest, HiddenAttributeLosesToAuthorDeclarations)
{
  // A presentational hint is below the *whole* author origin, not merely below
  // author selectors of equal specificity: an author rule exposes the element
  // (the UA sheet's own `div { display: block }` does not).  A UA-level
  // `[hidden] { display: none }` rule could not express this, because this
  // engine's cascade compares importance/specificity/order but not origin.
  auto doc = MakeDoc("<style>div { display: flex; }</style>"
                     "<body><div id=\"d\" hidden>x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#d").display, Display::kFlex);

  auto doc2 = MakeDoc("<style>* { display: block; }</style>"
                      "<body><span id=\"s\" hidden>x</span></body>");
  StyleEngine engine2;
  engine2.ApplyStyles(*doc2);
  // The point of this case is that the hint does not apply either -- a
  // universal author rule carries no more specificity than the hint, but
  // origin, not specificity, is what suppresses the hint.  The resolved value
  // is nevertheless the UA sheet's `inline` for <span>, because this engine's
  // cascade compares importance/specificity/order and has no origin dimension
  // (author `*` (0,0,0) loses to the UA `span` (0,0,1) here, where a real
  // browser would let the author win).  Recorded in the compatibility matrix.
  EXPECT_NE(Style(engine2, *doc2, "#s").display, Display::kNone);
}

TEST(StyleTest, HrUaBox)
{
  // §15.3.11: hr is a 1px inset rule with 0.5em block margins (auto inline
  // margins) and hidden overflow.  This engine has neither an inset border
  // style nor currentColor for border-color, so the same used values are a
  // solid gray border; it used to be a full-width black border-top with no
  // margin at all.
  auto doc = MakeDoc("<body><p>a</p><hr id=\"r\"><p>b</p></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& hr = Style(engine, *doc, "#r");
  EXPECT_EQ(hr.display, Display::kBlock);
  EXPECT_EQ(hr.overflow, Overflow::kHidden);
  EXPECT_FLOAT_EQ(hr.margin_top.value, 8.0f); // 0.5em
  EXPECT_FLOAT_EQ(hr.margin_bottom.value, 8.0f);
  EXPECT_TRUE(hr.margin_left_auto);
  EXPECT_TRUE(hr.margin_right_auto);
  EXPECT_EQ(hr.border_style, BorderStyle::kSolid);
  EXPECT_FLOAT_EQ(hr.border_top.value, 1.0f);
  EXPECT_FLOAT_EQ(hr.border_bottom.value, 1.0f);
  ASSERT_TRUE(hr.border_color.has_value());
  EXPECT_EQ(*hr.border_color, (css::Color{128, 128, 128, 255})); // = color: gray
  ASSERT_TRUE(hr.color.has_value());
  EXPECT_EQ(*hr.color, (css::Color{128, 128, 128, 255}));
}

TEST(StyleTest, FieldsetAndLegendUaBox)
{
  // §15.3.12: fieldset is a block with 2px inline margins, widget chrome and
  // 0.35em/0.625em block plus 0.75em inline padding.  It used to have no
  // border and no padding at all.  legend is a block (§15.3.3) with 2px inline
  // padding.
  auto doc = MakeDoc("<body><fieldset id=\"f\"><legend id=\"l\">L</legend></fieldset></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& f = Style(engine, *doc, "#f");
  EXPECT_EQ(f.display, Display::kBlock);
  EXPECT_FLOAT_EQ(f.margin_left.value, 2.0f);
  EXPECT_FLOAT_EQ(f.margin_right.value, 2.0f);
  EXPECT_FLOAT_EQ(f.padding_top.value, 5.6f);     // 0.35em
  EXPECT_FLOAT_EQ(f.padding_bottom.value, 10.0f); // 0.625em
  EXPECT_FLOAT_EQ(f.padding_left.value, 12.0f);   // 0.75em
  EXPECT_FLOAT_EQ(f.padding_right.value, 12.0f);
  EXPECT_EQ(f.border_style, BorderStyle::kSolid);
  EXPECT_FLOAT_EQ(f.border_top.value, 2.0f);
  EXPECT_FLOAT_EQ(f.border_left.value, 2.0f);
  const ComputedStyle& l = Style(engine, *doc, "#l");
  EXPECT_EQ(l.display, Display::kBlock);
  EXPECT_FLOAT_EQ(l.padding_left.value, 2.0f);
  EXPECT_FLOAT_EQ(l.padding_right.value, 2.0f);
}

TEST(StyleTest, DetailsAndSummaryAreBlocks)
{
  // §15.5.5: details and summary are display:block.  The disclosure marker
  // (`details > summary:first-of-type { display: list-item; list-style:
  // disclosure-closed inside }`) is NOT IMPLEMENTED -- the engine has no
  // :first-of-type, no disclosure-* list-style keywords and no ::marker box --
  // so a summary stays a plain block with no marker.
  auto doc = MakeDoc("<body><details id=\"d\"><summary id=\"s\">S</summary>body</details></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#d").display, Display::kBlock);
  const ComputedStyle& summary = Style(engine, *doc, "#s");
  EXPECT_EQ(summary.display, Display::kBlock);
  EXPECT_EQ(summary.list_style_type, ListStyleType::kNone);
}

// `list-style` is a shorthand for list-style-type (plus position/image, not
// modelled).  Ignoring it left the UA `ul { list-style-type: disc }` in place,
// so a page's `list-style: none` still painted a bullet in front of every item
// (baidu.com's hot-search list).
TEST(StyleTest, ListStyleShorthandSetsTheMarkerType)
{
  auto doc = MakeDoc("<body><ul id=\"u\" style=\"list-style: none\">"
                     "<li id=\"i\">x</li></ul></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_EQ(Style(engine, *doc, "#u").list_style_type, ListStyleType::kNone);
  EXPECT_EQ(Style(engine, *doc, "#i").list_style_type, ListStyleType::kNone);
}

// CSS Cascade 5 §6.1: the origin order is UA normal < user normal < author
// normal, so *every* author declaration beats *every* UA declaration whatever
// their specificities.  This engine's cascade compares importance / specificity
// / order but not origin, so the UA form-control rules added for §15.3.10 --
// which carry an attribute selector and therefore specificity (0,1,1) --
// outrank an author `input { ... }` type selector at (0,0,1) and the author is
// ignored.  This is a long-standing gap (`ul ul ul { list-style-type: square }`
// has always had the same shape); the test pins the *spec-correct* behaviour so
// the gap stays visible and is not mistaken for a working feature.  Fixing it
// means adding an origin dimension to the Candidate comparison.
TEST(StyleTest, AuthorDeclarationBeatsHigherSpecificityUaRule)
{
  auto doc = MakeDoc("<style>input { text-align: right; }</style>"
                     "<body><input id=\"s\" type=\"submit\" value=\"go\"></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  // UA says `input[type=submit] { text-align: center }` (0,1,1).
  EXPECT_EQ(Style(engine, *doc, "#s").text_align, TextAlign::kRight);
}

TEST(StyleTest, NotPseudoClassAppliesMinHeight)
{
  auto doc = MakeDoc("<body><style>body:not(.home-index-middle) #box { min-height: 28px; }</style>"
                     "<div id=\"box\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#box");
  ASSERT_TRUE(s.min_height.has_value());
  EXPECT_FALSE(s.min_height->percent);
  EXPECT_FLOAT_EQ(s.min_height->value, 28.0f);
}

TEST(StyleTest, PercentageOffsetsArePreserved)
{
  // left/top/right/bottom percentages must not be dropped at compute time;
  // layout resolves them against the containing block (Baidu's logo uses
  // position:absolute; left:50%; margin-left:-135px).
  auto doc = MakeDoc("<body><div style=\"position:absolute;left:50%;bottom:10px\"></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "div");
  EXPECT_FALSE(s.left_auto);
  EXPECT_TRUE(s.left.percent);
  EXPECT_FLOAT_EQ(s.left.value, 50.0f);
  EXPECT_FALSE(s.bottom_auto);
  EXPECT_FALSE(s.bottom.percent);
  EXPECT_FLOAT_EQ(s.bottom.value, 10.0f);
  EXPECT_TRUE(s.top_auto);
  EXPECT_TRUE(s.right_auto);
}
TEST(StyleTest, BackgroundClipTextDropsTransparentFill)
{
  // Gradient-headline pattern (background-clip:text + transparent fill, e.g.
  // acxun.github.io's .fluid): the engine cannot paint a background clipped
  // to glyph outlines, so a fully transparent fill would render the text
  // invisible. The transparent fill is dropped in favor of the inherited
  // color instead (documented deviation from CSS Backgrounds 3 §7.4).
  auto doc =
      MakeDoc("<html><head><style>"
              "body { color: #e6e0e9; }"
              ".fluid { color: transparent; -webkit-text-fill-color: transparent;"
              "         -webkit-background-clip: text; background-clip: text; }"
              "</style></head><body><h1><span class=\"fluid\">Acxun</span></h1></body></html>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, ".fluid");
  ASSERT_TRUE(s.color.has_value());
  EXPECT_EQ(*s.color, (css::Color{0xe6, 0xe0, 0xe9, 255}));
}

TEST(StyleTest, BackgroundClipTextKeepsOpaqueColor)
{
  // background-clip:text with a non-transparent color keeps that color: the
  // fallback only rescues fully transparent fills.
  auto doc = MakeDoc("<body><style>.clip { background-clip: text; color: red; }</style>"
                     "<span class=\"clip\">x</span></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, ".clip");
  ASSERT_TRUE(s.color.has_value());
  EXPECT_EQ(*s.color, (css::Color{255, 0, 0, 255}));
}

TEST(StyleTest, TransparentColorWithoutClipStaysTransparent)
{
  // color: transparent alone must stay transparent (no regression for pages
  // that intentionally hide text without background-clip).
  auto doc = MakeDoc("<body><style>.ghost { color: transparent; }</style>"
                     "<span class=\"ghost\">x</span></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, ".ghost");
  ASSERT_TRUE(s.color.has_value());
  EXPECT_EQ(s.color->a, 0);
}

// ---------------------------------------------------------------------------
// CSS linear-gradient backgrounds (CSS Images 3 §3.1.1).
// ---------------------------------------------------------------------------

TEST(StyleTest, LinearGradientBackgroundLayersParse)
{
  // The real baidu.com search-box rule: two layers, the white interior
  // clipped to the padding box and the angled brand gradient clipped to the
  // border box (so it shows through the 1.5px transparent border).
  auto doc = MakeDoc("<body><div id=\"box\" style=\""
                     "background: linear-gradient(white, white) padding-box,"
                     " linear-gradient(160deg, #3377fe, #4c6fff, #8370ff, #ba59ff) border-box\">"
                     "x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#box");

  ASSERT_EQ(s.background_gradients.size(), 2u);
  const LinearGradient& white = s.background_gradients[0];
  EXPECT_FLOAT_EQ(white.angle_deg, 180.0F); // default `to bottom`
  EXPECT_EQ(white.clip, LinearGradient::Clip::kPaddingBox);
  ASSERT_EQ(white.stops.size(), 2u);
  EXPECT_EQ(white.stops[0].color, (css::Color{255, 255, 255, 255}));
  EXPECT_FLOAT_EQ(white.stops[0].position, 0.0F);
  EXPECT_EQ(white.stops[1].color, (css::Color{255, 255, 255, 255}));
  EXPECT_FLOAT_EQ(white.stops[1].position, 1.0F);

  const LinearGradient& border = s.background_gradients[1];
  EXPECT_FLOAT_EQ(border.angle_deg, 160.0F);
  EXPECT_EQ(border.clip, LinearGradient::Clip::kBorderBox);
  ASSERT_EQ(border.stops.size(), 4u);
  EXPECT_EQ(border.stops[0].color, (css::Color{0x33, 0x77, 0xfe, 255}));
  EXPECT_EQ(border.stops[1].color, (css::Color{0x4c, 0x6f, 0xff, 255}));
  EXPECT_EQ(border.stops[2].color, (css::Color{0x83, 0x70, 0xff, 255}));
  EXPECT_EQ(border.stops[3].color, (css::Color{0xba, 0x59, 0xff, 255}));
  EXPECT_FLOAT_EQ(border.stops[0].position, 0.0F);
  EXPECT_FLOAT_EQ(border.stops[1].position, 1.0F / 3.0F);
  EXPECT_FLOAT_EQ(border.stops[2].position, 2.0F / 3.0F);
  EXPECT_FLOAT_EQ(border.stops[3].position, 1.0F);
}

TEST(StyleTest, BackgroundShorthandParsesSingleGradient)
{
  // baidu.com's `百度一下` button.
  auto doc = MakeDoc("<body><div id=\"submit\" style=\""
                     "background: linear-gradient(136deg, #286aff, #4e6ef2, #7274f9, #9f66ff)"
                     "\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#submit");
  ASSERT_EQ(s.background_gradients.size(), 1u);
  const LinearGradient& g = s.background_gradients[0];
  EXPECT_FLOAT_EQ(g.angle_deg, 136.0F);
  EXPECT_EQ(g.clip, LinearGradient::Clip::kBorderBox);
  ASSERT_EQ(g.stops.size(), 4u);
  EXPECT_EQ(g.stops[0].color, (css::Color{0x28, 0x6a, 0xff, 255}));
  EXPECT_EQ(g.stops[3].color, (css::Color{0x9f, 0x66, 0xff, 255}));
  EXPECT_FLOAT_EQ(g.stops[1].position, 1.0F / 3.0F);
}

TEST(StyleTest, LinearGradientToRightWithRgbaAndTransparentStops)
{
  // Commas inside rgba() must not split the layer; `to right` is 90deg; the
  // alpha stops keep their alpha.
  auto doc = MakeDoc("<body><div id=\"g\" style=\"background-image: "
                     "linear-gradient(to right, rgba(255, 0, 0, 0.5) 0%, transparent 100%)\">"
                     "x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#g");
  ASSERT_EQ(s.background_gradients.size(), 1u);
  const LinearGradient& g = s.background_gradients[0];
  EXPECT_FLOAT_EQ(g.angle_deg, 90.0F);
  ASSERT_EQ(g.stops.size(), 2u);
  EXPECT_EQ(g.stops[0].color, (css::Color{255, 0, 0, 128}));
  EXPECT_FLOAT_EQ(g.stops[0].position, 0.0F);
  EXPECT_EQ(g.stops[1].color, (css::Color{0, 0, 0, 0}));
  EXPECT_FLOAT_EQ(g.stops[1].position, 1.0F);
}

TEST(StyleTest, LinearGradientAutoDistributesMissingStopPositions)
{
  // Middle stop at 25%; the missing first/last default to 0/1.
  auto doc = MakeDoc("<body><div id=\"g\" style=\"background-image: "
                     "linear-gradient(red, green 25%, blue)\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#g");
  ASSERT_EQ(s.background_gradients.size(), 1u);
  const std::vector<LinearGradientStop>& stops = s.background_gradients[0].stops;
  ASSERT_EQ(stops.size(), 3u);
  EXPECT_FLOAT_EQ(stops[0].position, 0.0F);
  EXPECT_FLOAT_EQ(stops[1].position, 0.25F);
  EXPECT_FLOAT_EQ(stops[2].position, 1.0F);
}

TEST(StyleTest, LinearGradientAngleUnits)
{
  auto doc = MakeDoc("<body><style>"
                     ".rad { background-image: linear-gradient(0.5turn, red, blue); }"
                     ".deg { background-image: linear-gradient(270deg, red, blue); }"
                     ".grad { background-image: linear-gradient(100grad, red, blue); }"
                     ".left { background-image: linear-gradient(to left, red, blue); }"
                     ".bottom { background-image: linear-gradient(to bottom, red, blue); }"
                     "</style><div class=\"rad\"></div><div class=\"deg\"></div>"
                     "<div class=\"grad\"></div><div class=\"left\"></div>"
                     "<div class=\"bottom\"></div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  ASSERT_EQ(Style(engine, *doc, ".rad").background_gradients.size(), 1u);
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".rad").background_gradients[0].angle_deg, 180.0F);
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".deg").background_gradients[0].angle_deg, 270.0F);
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".grad").background_gradients[0].angle_deg, 90.0F);
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".left").background_gradients[0].angle_deg, 270.0F);
  EXPECT_FLOAT_EQ(Style(engine, *doc, ".bottom").background_gradients[0].angle_deg, 180.0F);
}

TEST(StyleTest, BackgroundClipListMapsToGradientLayers)
{
  auto doc = MakeDoc("<body><div id=\"g\" style=\""
                     "background-image: linear-gradient(red, blue),"
                     " linear-gradient(lime, navy);"
                     "background-clip: padding-box, content-box\">x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#g");
  ASSERT_EQ(s.background_gradients.size(), 2u);
  EXPECT_EQ(s.background_gradients[0].clip, LinearGradient::Clip::kPaddingBox);
  EXPECT_EQ(s.background_gradients[1].clip, LinearGradient::Clip::kContentBox);
}

TEST(StyleTest, BackgroundShorthandResetsGradientList)
{
  // A shorthand without a gradient replaces the image list entirely.
  auto doc = MakeDoc("<body><div id=\"reset\" style=\""
                     "background-image: linear-gradient(red, blue); background: #fff\">"
                     "x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#reset");
  EXPECT_TRUE(s.background_gradients.empty());
  ASSERT_TRUE(s.background_color.has_value());
  EXPECT_EQ(*s.background_color, (css::Color{255, 255, 255, 255}));
}

TEST(StyleTest, BackgroundImageGradientReplacesEarlierGradient)
{
  // Declaration order inside the block is preserved by the cascade: the later
  // background-image wins and replaces (not appends to) the earlier list.
  auto doc = MakeDoc("<body><div id=\"replace\" style=\""
                     "background-image: linear-gradient(red, blue);"
                     "background-image: linear-gradient(lime, navy)\">"
                     "x</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& s = Style(engine, *doc, "#replace");
  ASSERT_EQ(s.background_gradients.size(), 1u);
  ASSERT_EQ(s.background_gradients[0].stops.size(), 2u);
  EXPECT_EQ(s.background_gradients[0].stops[0].color, (css::Color{0, 255, 0, 255}));
}

TEST(StyleTest, MalformedAndUnsupportedGradientsAreIgnored)
{
  // No crash, no background: malformed stop lists, a single stop, the
  // unimplemented radial/repeating variants, and background-clip:text.
  auto doc = MakeDoc("<body>"
                     "<div id=\"one\" style=\"background-image: linear-gradient(red)\"></div>"
                     "<div id=\"bad\" style=\"background-image: "
                     "linear-gradient(red, banana, blue)\"></div>"
                     "<div id=\"repeat\" style=\"background-image: "
                     "repeating-linear-gradient(red, blue 20px)\"></div>"
                     "<div id=\"radial\" style=\"background-image: "
                     "radial-gradient(red, blue)\"></div>"
                     "<div id=\"text\" style=\"background-image: "
                     "linear-gradient(red, blue); background-clip: text\"></div>"
                     "<div id=\"unclosed\" style=\"background-image: "
                     "linear-gradient(red, blue\"></div>"
                     "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  EXPECT_TRUE(Style(engine, *doc, "#one").background_gradients.empty());
  EXPECT_TRUE(Style(engine, *doc, "#bad").background_gradients.empty());
  EXPECT_TRUE(Style(engine, *doc, "#repeat").background_gradients.empty());
  EXPECT_TRUE(Style(engine, *doc, "#radial").background_gradients.empty());
  EXPECT_TRUE(Style(engine, *doc, "#text").background_gradients.empty());
  EXPECT_TRUE(Style(engine, *doc, "#unclosed").background_gradients.empty());
}

TEST(StyleTest, BorderRadiusInheritCopiesParentComputedValue)
{
  // baidu.com's search-box gradient layer uses `border-radius: inherit`; the
  // CSS-wide keyword pass only resolves inherited properties, so the
  // border-radius handler must copy the parent computed radius itself.
  auto doc = MakeDoc("<body><div style=\"border-radius:19px\">"
                     "<span id=\"child\" style=\"border-radius:inherit\"></span>"
                     "</div></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& child = Style(engine, *doc, "#child");
  ASSERT_TRUE(child.border_radius.has_value());
  EXPECT_FLOAT_EQ(child.border_radius->value, 19.0F);
  EXPECT_FALSE(child.border_radius->percent);
}

// WHATWG HTML §15.3.4 Text-level semantics: ins/u are underlined, del/s/strike
// are struck through, abbr[title] gets a dotted underline.  The engine models
// text-decoration-line as the underline / line-through flags and
// text-decoration-style as solid / dotted (a shorthand value lists the line
// keywords in any order, optionally with the style keyword).
TEST(StyleTest, TextDecorationLineThroughAndDottedFromUaAndShorthand)
{
  auto doc =
      MakeDoc("<body>"
              "<del id=\"del\">d</del><ins id=\"ins\">i</ins><s id=\"s\">s</s><u id=\"u\">u</u>"
              "<abbr id=\"abbr\" title=\"tip\">a</abbr><abbr id=\"abbr2\">a</abbr>"
              "<span id=\"lt\" style=\"text-decoration: line-through\">x</span>"
              "<span id=\"both\" style=\"text-decoration: underline line-through\">x</span>"
              "<span id=\"both2\" style=\"text-decoration: line-through underline\">x</span>"
              "<span id=\"solid\" style=\"text-decoration: line-through solid\">x</span>"
              "<span id=\"none\" style=\"text-decoration: none\">x</span>"
              "<span id=\"over\" style=\"text-decoration: overline\">x</span>"
              "<span id=\"plain\">x</span>"
              "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& del = Style(engine, *doc, "#del");
  EXPECT_TRUE(del.text_decoration_line_through);
  EXPECT_FALSE(del.text_decoration_underline);
  EXPECT_EQ(del.text_decoration_style, TextDecorationStyle::kSolid);

  const ComputedStyle& ins = Style(engine, *doc, "#ins");
  EXPECT_TRUE(ins.text_decoration_underline);
  EXPECT_FALSE(ins.text_decoration_line_through);

  EXPECT_TRUE(Style(engine, *doc, "#s").text_decoration_line_through);
  EXPECT_TRUE(Style(engine, *doc, "#u").text_decoration_underline);

  const ComputedStyle& abbr = Style(engine, *doc, "#abbr");
  EXPECT_TRUE(abbr.text_decoration_underline);
  EXPECT_EQ(abbr.text_decoration_style, TextDecorationStyle::kDotted);
  // Only an abbr carrying a title gets the UA underline.
  EXPECT_FALSE(Style(engine, *doc, "#abbr2").text_decoration_underline);

  EXPECT_TRUE(Style(engine, *doc, "#lt").text_decoration_line_through);
  EXPECT_FALSE(Style(engine, *doc, "#lt").text_decoration_underline);
  // Shorthand order is free; both line flags combine.
  for (const char* id : {"#both", "#both2"}) {
    EXPECT_TRUE(Style(engine, *doc, id).text_decoration_underline) << id;
    EXPECT_TRUE(Style(engine, *doc, id).text_decoration_line_through) << id;
  }
  const ComputedStyle& solid = Style(engine, *doc, "#solid");
  EXPECT_TRUE(solid.text_decoration_line_through);
  EXPECT_EQ(solid.text_decoration_style, TextDecorationStyle::kSolid);

  const ComputedStyle& none = Style(engine, *doc, "#none");
  EXPECT_FALSE(none.text_decoration_underline);
  EXPECT_FALSE(none.text_decoration_line_through);
  // overline is NOT IMPLEMENTED: the keyword is ignored.
  EXPECT_FALSE(Style(engine, *doc, "#over").text_decoration_underline);
  EXPECT_FALSE(Style(engine, *doc, "#over").text_decoration_line_through);

  // CSSOM serializes the decoration back out (and always includes the key).
  EXPECT_EQ(SerializeForCssom(del).at("text-decoration"), "line-through");
  EXPECT_EQ(SerializeForCssom(abbr).at("text-decoration"), "underline dotted");
  EXPECT_EQ(SerializeForCssom(ins).at("text-decoration"), "underline");
  EXPECT_EQ(SerializeForCssom(Style(engine, *doc, "#plain")).at("text-decoration"), "none");

  // Decoration propagates to inline descendants (the engine models
  // text-decoration as inherited; see the resolver comment in style_engine).
  auto nested = MakeDoc("<body><del id=\"outer\"><span id=\"inner\">x</span></del></body>");
  StyleEngine nested_engine;
  nested_engine.ApplyStyles(*nested);
  EXPECT_TRUE(Style(nested_engine, *nested, "#inner").text_decoration_line_through);
}

TEST(StyleTest, AuthorTextDecorationOverridesUaModRules)
{
  auto doc = MakeDoc("<body><style>del { text-decoration: none; }</style>"
                     "<del id=\"d\">x</del></body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);
  const ComputedStyle& d = Style(engine, *doc, "#d");
  EXPECT_FALSE(d.text_decoration_line_through);
  EXPECT_FALSE(d.text_decoration_underline);
}

// WHATWG HTML §15.3.3/§15.3.7/§15.5.14/§15.5.15 UA rules added for <menu>,
// <search>, <dialog>, <progress> and <meter>.
TEST(StyleTest, UaRulesForMenuSearchDialogProgressAndMeter)
{
  auto doc =
      MakeDoc("<body>"
              "<menu id=\"menu\"><li id=\"item\"><menu id=\"nested\"><li id=\"nested-item\">b</li>"
              "</menu></li></menu>"
              "<search id=\"search\">x</search>"
              "<dialog id=\"closed\">hidden</dialog>"
              "<dialog id=\"open\" open>visible</dialog>"
              "<progress id=\"progress\"></progress>"
              "<meter id=\"meter\"></meter>"
              "<span id=\"fit\" style=\"width: fit-content\">f</span>"
              "</body>");
  StyleEngine engine;
  engine.ApplyStyles(*doc);

  const ComputedStyle& menu = Style(engine, *doc, "#menu");
  EXPECT_EQ(menu.display, Display::kBlock);
  EXPECT_EQ(menu.list_style_type, ListStyleType::kDisc);
  EXPECT_FLOAT_EQ(menu.padding_left.value, 40.0f);
  EXPECT_FLOAT_EQ(menu.margin_top.value, 16.0f);
  EXPECT_EQ(Style(engine, *doc, "#item").display, Display::kListItem);
  // Nested menu lists switch to a circle at depth two.
  EXPECT_EQ(Style(engine, *doc, "#nested").list_style_type, ListStyleType::kCircle);
  EXPECT_EQ(Style(engine, *doc, "#nested-item").display, Display::kListItem);

  EXPECT_EQ(Style(engine, *doc, "#search").display, Display::kBlock);

  // dialog is hidden until [open]; open dialogs are absolutely positioned,
  // shrink-to-fit and horizontally centered through auto margins.
  EXPECT_EQ(Style(engine, *doc, "#closed").display, Display::kNone);
  const ComputedStyle& open = Style(engine, *doc, "#open");
  EXPECT_EQ(open.display, Display::kBlock);
  EXPECT_EQ(open.position, Position::kAbsolute);
  EXPECT_TRUE(open.margin_left_auto);
  EXPECT_TRUE(open.margin_right_auto);
  ASSERT_TRUE(open.width.has_value());
  EXPECT_TRUE(open.width->fit_content);
  EXPECT_FLOAT_EQ(open.padding_left.value, 16.0f); // padding: 1em
  EXPECT_FLOAT_EQ(open.border_left.value, 3.0f);   // border: solid = medium

  // progress/meter are inline-block replaced boxes with this engine's
  // 10em x 1em native gauge size.
  for (const char* id : {"#progress", "#meter"}) {
    const ComputedStyle& gauge = Style(engine, *doc, id);
    EXPECT_EQ(gauge.display, Display::kInlineBlock);
    ASSERT_TRUE(gauge.width.has_value());
    ASSERT_TRUE(gauge.height.has_value());
    EXPECT_FLOAT_EQ(gauge.width->value, 160.0f);
    EXPECT_FLOAT_EQ(gauge.height->value, 16.0f);
  }

  // width: fit-content parses (and serializes) for ordinary elements too.
  const ComputedStyle& fit = Style(engine, *doc, "#fit");
  ASSERT_TRUE(fit.width.has_value());
  EXPECT_TRUE(fit.width->fit_content);
  EXPECT_EQ(SerializeForCssom(fit).at("width"), "fit-content");
}
} // namespace
} // namespace neko::style
