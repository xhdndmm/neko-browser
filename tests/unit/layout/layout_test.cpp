#include "neko/dom/query.h"
#include "neko/graphics/font_registry.h"
#include "neko/graphics/system_fonts.h"
#include "neko/html/parser.h"
#include "neko/image/image.h"
#include "neko/layout/form_control.h"
#include "neko/layout/layout_tree.h"
#include "neko/style/style_engine.h"

#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace neko::layout {
namespace {

struct Page
{
  std::unique_ptr<dom::Document> doc;
  style::StyleEngine styles;
  std::unique_ptr<LayoutBox> root;
};

Page Build(std::string_view html, float viewport = 800.0f)
{
  Page page;
  page.doc = html::Parser(html).Parse();
  page.styles.ApplyStyles(*page.doc);
  layout::LayoutEngine engine(page.styles);
  page.root = engine.BuildLayoutTree(*page.doc, viewport);
  return page;
}

const LayoutBox* FindBox(const LayoutBox& box, std::string_view selector, dom::Document& doc)
{
  dom::Element* element = dom::QuerySelector(doc, selector);
  if (element == nullptr) {
    return nullptr;
  }
  // Depth-first search for the box whose element matches.
  if (box.element == element) {
    return &box;
  }
  for (const auto& child : box.children) {
    if (const LayoutBox* found = FindBox(*child, selector, doc)) {
      return found;
    }
  }
  return nullptr;
}

// Finds the first inline-block box within |box| (via line box block_boxes)
// whose element matches |element|; surfaces the containing InlineBox too.
const LayoutBox*
FindInlineBlock(const LayoutBox& box, const dom::Element* element, const InlineBox*& holder)
{
  for (const Line& line : box.lines) {
    for (const InlineBox& ib : line.boxes) {
      if (ib.block_box != nullptr && ib.block_box->element == element) {
        holder = &ib;
        return ib.block_box.get();
      }
      if (ib.block_box != nullptr) {
        if (const LayoutBox* found = FindInlineBlock(*ib.block_box, element, holder)) {
          return found;
        }
      }
    }
  }
  for (const auto& child : box.children) {
    if (const LayoutBox* found = FindInlineBlock(*child, element, holder)) {
      return found;
    }
  }
  return nullptr;
}

// The border-box chrome (borders + padding) of |box|, i.e. what it adds around
// its content box.
float ChromeWidth(const LayoutBox& box)
{
  return box.border_left + box.border_right + box.padding_left + box.padding_right;
}

float ChromeHeight(const LayoutBox& box)
{
  return box.border_top + box.border_bottom + box.padding_top + box.padding_bottom;
}

// The box of an in-flow form control, which is laid out as an atomic inline box.
const LayoutBox* FindControl(const Page& page, std::string_view selector)
{
  dom::Element* element = dom::QuerySelector(*page.doc, selector);
  if (element == nullptr) {
    return nullptr;
  }
  const InlineBox* holder = nullptr;
  return FindInlineBlock(*page.root, element, holder);
}

// Number of atomic inline boxes with laid-out content (form controls and
// inline-blocks) in |box|'s own lines.
std::size_t CountAtomicBoxes(const LayoutBox& box)
{
  std::size_t count = 0;
  for (const Line& line : box.lines) {
    for (const InlineBox& ib : line.boxes) {
      if (ib.block_box != nullptr) {
        ++count;
      }
    }
  }
  return count;
}

// A <pre> with a newline is two lines; with whitespace collapsed it was one, which
// is what broke the ASCII art on a real page (the style-side rule is asserted in
// StyleTest.PreElementPreservesWhitespaceByDefault).
// A table inside <center> must still lay out its cells as columns: with <center>
// treated as an unknown inline the cells got no geometry at all (the whole table
// collapsed into stacked content on a real page).
// Intrinsic widths must be *outer* widths: a box's own padding/border and a list
// item's marker gutter belong to the space it needs.  Without them a shrink-to-fit
// container (an auto-width table) came out narrower than its own content, so the
// text wrapped where a browser would not -- miaow.com's list broke after "(" for
// exactly this reason (the table sized to the text width, 213, while the item's
// content box was 213 minus the list padding and the marker gap).
TEST(LayoutTest, AutoWidthTableAccountsForChildPaddingAndMarker)
{
  Page page = Build("<html><body><table id=\"t\"><tr><td><ul>"
                    "<li id=\"li\">Christian (ClearCase page)</li>"
                    "</ul></td></tr></table></body></html>");
  const LayoutBox* li = FindBox(*page.root, "#li", *page.doc);
  ASSERT_NE(li, nullptr);
  // One line: the table must be wide enough for the text plus the marker gutter.
  EXPECT_EQ(li->lines.size(), 1u);

  // The same content without the wrapper is the control (one line there too).
  Page control = Build("<html><body><ul><li id=\"li2\">Christian (ClearCase page)</li>"
                       "</ul></body></html>");
  const LayoutBox* li2 = FindBox(*control.root, "#li2", *control.doc);
  ASSERT_NE(li2, nullptr);
  EXPECT_EQ(li2->lines.size(), 1u);
}

// A whitespace-only inline piece still occupies a space on its line.  Measuring it
// as zero made an auto-width table exactly one space narrower than the line it has
// to hold, so the last word wrapped (miaow.com's list, whose text is split across
// <a> elements with " (" between them).
TEST(LayoutTest, AutoWidthTableCountsWhitespaceBetweenInlinePieces)
{
  Page page = Build("<html><body><table><tr><td><ul><li id=\"li\">"
                    "<a href=\"#\">Christian</a> (<a href=\"#\">ClearCase page</a>)"
                    "</li></ul></td></tr></table></body></html>");
  const LayoutBox* li = FindBox(*page.root, "#li", *page.doc);
  ASSERT_NE(li, nullptr);
  EXPECT_EQ(li->lines.size(), 1u);

  // The same content with an explicit width is the control: it must also be one
  // line, so a failure above is about the intrinsic width, not about wrapping.
  // The width is generous because this harness has no font registry: layout falls
  // back to a per-character estimate (26 characters x 16px), much wider than the
  // real advance a browser measures.
  Page explicit_width = Build("<html><body><table style=\"width:700px\"><tr><td><ul><li id=\"li2\">"
                              "<a href=\"#\">Christian</a> (<a href=\"#\">ClearCase page</a>)"
                              "</li></ul></td></tr></table></body></html>");
  const LayoutBox* li2 = FindBox(*explicit_width.root, "#li2", *explicit_width.doc);
  ASSERT_NE(li2, nullptr);
  EXPECT_EQ(li2->lines.size(), 1u);
}

TEST(LayoutTest, CenterWrapperKeepsTableColumns)
{
  Page page = Build("<html><body><center><table><tr>"
                    "<td id=\"a\">L</td><td id=\"b\">M</td><td id=\"c\">R</td>"
                    "</tr></table></center></body></html>");
  const LayoutBox* a = FindBox(*page.root, "#a", *page.doc);
  const LayoutBox* b = FindBox(*page.root, "#b", *page.doc);
  const LayoutBox* c = FindBox(*page.root, "#c", *page.doc);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);
  // One row: same y, increasing x.
  EXPECT_FLOAT_EQ(a->y, b->y);
  EXPECT_FLOAT_EQ(b->y, c->y);
  EXPECT_LT(a->x, b->x);
  EXPECT_LT(b->x, c->x);
  EXPECT_GT(a->width, 0.0f);
}

TEST(LayoutTest, PreKeepsItsNewlinesAsSeparateLines)
{
  Page page = Build("<html><body><pre id=\"p\">first\n  second</pre></body></html>");
  const LayoutBox* pre = FindBox(*page.root, "#p", *page.doc);
  ASSERT_NE(pre, nullptr);
  ASSERT_EQ(pre->lines.size(), 2u);
  // The leading two spaces survive as part of the second line's text.
  ASSERT_FALSE(pre->lines[1].runs.empty());
  EXPECT_NE(pre->lines[1].runs.front().text.find("second"), std::string::npos);

  // The same text in a normal block collapses to one line, which is the control.
  Page collapsed = Build("<html><body><div id=\"d\">first\n  second</div></body></html>");
  const LayoutBox* div = FindBox(*collapsed.root, "#d", *collapsed.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->lines.size(), 1u);
}

TEST(LayoutTest, BlockFillsContainingBlock)
{
  Page page = Build("<body><div>x</div></body>");
  ASSERT_NE(page.root, nullptr);

  const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
  ASSERT_NE(body, nullptr);
  // body margin 8px each side; border box fills 800 - 16.
  EXPECT_FLOAT_EQ(body->x, 8.0f);
  EXPECT_FLOAT_EQ(body->width, 784.0f);

  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  // div fills the body content box (starts at body content x = 8).
  EXPECT_FLOAT_EQ(div->x, 8.0f);
  EXPECT_FLOAT_EQ(div->width, 784.0f);
}

TEST(LayoutTest, LegacyAlignmentPositionsTablesAndPreservesAutoMargins)
{
  Page page = Build("<body style='margin:0'><center><form>"
                    "<table style='width:400px'><tr><td align=RIGHT>"
                    "<div id=rhs style='width:80px'>end</div></td></tr></table>"
                    "<div id=auto style='width:100px;margin-right:auto'>start</div>"
                    "<div id=css style='text-align:center'><div id=child style='width:100px'>"
                    "centered text</div></div></form></center></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  const LayoutBox* rhs = FindBox(*page.root, "#rhs", *page.doc);
  const LayoutBox* start = FindBox(*page.root, "#auto", *page.doc);
  const LayoutBox* child = FindBox(*page.root, "#child", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_NE(rhs, nullptr);
  ASSERT_NE(start, nullptr);
  ASSERT_NE(child, nullptr);
  EXPECT_FLOAT_EQ(table->x, 200);
  EXPECT_FLOAT_EQ(rhs->x, 520);
  EXPECT_FLOAT_EQ(start->x, 0);
  EXPECT_FLOAT_EQ(child->x, 0);
}

TEST(LayoutTest, CellAlignmentIsInheritedAndAuthorStyleCanOverrideIt)
{
  Page page = Build("<body style='margin:0'><table align=center style='width:400px'>"
                    "<tr align=right><td><div id=a style='width:40px'>X</div></td></tr>"
                    "<tr><td align=middle><div id=b style='width:40px'>Y</div></td></tr>"
                    "<tr><td align=right style='text-align:left'>"
                    "<div id=c style='width:40px'>Z</div></td></tr></table></body>");
  const LayoutBox* a = FindBox(*page.root, "#a", *page.doc);
  const LayoutBox* b = FindBox(*page.root, "#b", *page.doc);
  const LayoutBox* c = FindBox(*page.root, "#c", *page.doc);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);
  EXPECT_FLOAT_EQ(a->x, 560);
  EXPECT_FLOAT_EQ(b->x, 380);
  EXPECT_FLOAT_EQ(c->x, 200);
}

TEST(LayoutTest, BlockButtonRetainsLabelPositionWhenItsBoxIsAligned)
{
  Page page = Build("<body style='margin:0'><div align=center>"
                    "<input type=submit value=Go style='display:block;box-sizing:border-box;"
                    "width:140px;height:40px;margin:4px;padding:0;border:none'></div></body>");
  const LayoutBox* button = FindBox(*page.root, "input", *page.doc);
  ASSERT_NE(button, nullptr);
  ASSERT_EQ(button->lines.size(), 1u);
  ASSERT_EQ(button->lines.front().runs.size(), 1u);
  const TextRun& label = button->lines.front().runs.front();
  EXPECT_FLOAT_EQ(button->x, 330);
  EXPECT_FLOAT_EQ(label.x + label.width / 2, 400);
  EXPECT_FLOAT_EQ(label.y + label.font_size / 2, button->y + 20);
}

// margin: 0 auto centers a block with a definite width (CSS 2.1 §10.3.3).
TEST(LayoutTest, MarginAutoCentersBlock)
{
  Page page = Build("<body style=\"margin:0\">"
                    "<div style=\"width:200px;margin:0 auto\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  // Leftover = 800 - 200 = 600, split into two margins of 300.
  EXPECT_FLOAT_EQ(div->x, 300.0f);
  EXPECT_FLOAT_EQ(div->width, 200.0f);
}

// margin: 0 auto centers a shrink-wrapped table.
TEST(LayoutTest, MarginAutoCentersTable)
{
  Page page = Build("<body style=\"margin:0\">"
                    "<table style=\"margin:0 auto\"><tr><td>hi</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  // The table shrink-wraps its content and sits centered: its centre on the
  // 800px viewport is 400.
  EXPECT_FLOAT_EQ(table->x + table->width / 2.0f, 400.0f);
}

// A block with max-width + margin:0 auto centers within a viewport wider than
// the max-width (e.g. body { max-width:1200px; margin:0 auto }).
TEST(LayoutTest, MaxWidthAutoMarginCentersBlock)
{
  Page page = Build("<body style=\"margin:0 auto;max-width:1200px\">x</body>", 1300.0f);
  const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
  ASSERT_NE(body, nullptr);
  EXPECT_FLOAT_EQ(body->width, 1200.0f);
  // leftover 1300 - 1200 = 100 split into 50/50.
  EXPECT_FLOAT_EQ(body->x, 50.0f);
}

TEST(LayoutTest, VerticalStacking)
{
  Page page = Build("<body><div>one</div><div>two</div></body>");
  const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
  ASSERT_NE(body, nullptr);
  ASSERT_EQ(body->children.size(), 2u);
  const LayoutBox* first = body->children[0].get();
  const LayoutBox* second = body->children[1].get();
  EXPECT_FLOAT_EQ(second->y, first->y + first->height);
  // body border box bottom coincides with the last child's bottom.
  EXPECT_FLOAT_EQ(body->y + body->height, second->y + second->height);
}

// Returns the vertical gap between two adjacent block boxes.
float VGap(const LayoutBox& first, const LayoutBox& second)
{
  return (second.y - (first.y + first.height));
}

TEST(LayoutTest, AdjoiningSiblingMarginsCollapse)
{
  // Regression: every pair of vertical margins used to be *summed*.  Since the
  // UA sheet gives `p { margin: 1em 0 }`, two adjacent paragraphs rendered
  // with 32px between them instead of the specified 16px -- the single largest
  // source of visual divergence from other browsers, visible on nearly every
  // page.  CSS 2.1 8.3.1: adjoining margins collapse to the largest of the
  // positive margins plus the most negative of the negative ones.
  {
    Page page = Build("<body><p style=\"margin:16px 0;height:20px\">A</p>"
                      "<p style=\"margin:16px 0;height:20px\">B</p></body>");
    const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
    ASSERT_NE(body, nullptr);
    ASSERT_EQ(body->children.size(), 2u);
    EXPECT_FLOAT_EQ(VGap(*body->children[0], *body->children[1]), 16.0f);
  }
  // max(), not the sum: 40 and 10 collapse to 40.
  {
    Page page = Build("<body><div style=\"margin:0 0 40px;height:20px\"></div>"
                      "<div style=\"margin:10px 0 0;height:20px\"></div></body>");
    const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
    ASSERT_NE(body, nullptr);
    ASSERT_EQ(body->children.size(), 2u);
    EXPECT_FLOAT_EQ(VGap(*body->children[0], *body->children[1]), 40.0f);
  }
  // A run of siblings collapses pairwise, so the middle box's margins are
  // absorbed on both sides.
  {
    Page page = Build("<body><div style=\"height:20px\"></div>"
                      "<div style=\"margin:25px 0;height:20px\"></div>"
                      "<div style=\"height:20px\"></div></body>");
    const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
    ASSERT_NE(body, nullptr);
    ASSERT_EQ(body->children.size(), 3u);
    EXPECT_FLOAT_EQ(VGap(*body->children[0], *body->children[1]), 25.0f);
    EXPECT_FLOAT_EQ(VGap(*body->children[1], *body->children[2]), 25.0f);
  }
  // One positive plus one negative: they add (CSS 2.1 8.3.1), so the boxes
  // overlap rather than leaving a gap.
  {
    Page page = Build("<body><div style=\"height:20px\"></div>"
                      "<div style=\"margin-top:-20px;height:20px\"></div></body>");
    const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
    ASSERT_NE(body, nullptr);
    ASSERT_EQ(body->children.size(), 2u);
    EXPECT_FLOAT_EQ(VGap(*body->children[0], *body->children[1]), -20.0f);
  }
}

TEST(LayoutTest, MarginsDoNotCollapseAcrossInlineContentOrBfcRoots)
{
  // Line boxes between two blocks separate their margins, so they must not
  // collapse (CSS 2.1 8.3.1: "no line box ... separates them").
  {
    Page page = Build("<body><div style=\"margin-bottom:30px;height:20px\"></div>"
                      "some text"
                      "<div style=\"margin-top:30px;height:20px\"></div></body>");
    const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
    ASSERT_NE(body, nullptr);
    ASSERT_EQ(body->children.size(), 2u);
    EXPECT_GT(VGap(*body->children[0], *body->children[1]), 0.0f);
  }
  // A block formatting context root does not let its children's margins
  // collapse through its own boundary, so the gap survives.
  {
    Page page = Build("<body><div style=\"overflow:hidden\">"
                      "<div style=\"height:20px\"></div>"
                      "<div style=\"margin-top:20px;height:20px\"></div></div></body>");
    const LayoutBox* outer = FindBox(*page.root, "div", *page.doc);
    ASSERT_NE(outer, nullptr);
    ASSERT_EQ(outer->children.size(), 2u);
    EXPECT_FLOAT_EQ(VGap(*outer->children[0], *outer->children[1]), 20.0f);
  }
}

TEST(LayoutTest, BoxModelWithPaddingBorderMargin)
{
  Page page = Build("<body><div style=\"width: 200px; padding: 10px; border: 2px solid; "
                    "margin: 5px\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 224.0f); // 200 + 2*10 + 2*2
  EXPECT_FLOAT_EQ(div->content_width(), 200.0f);
  EXPECT_FLOAT_EQ(div->margin_top, 5.0f);
  EXPECT_FLOAT_EQ(div->border_top, 2.0f);
  EXPECT_FLOAT_EQ(div->padding_top, 10.0f);
}

TEST(LayoutTest, BorderBoxWidthIncludesPaddingAndBorder)
{
  // box-sizing: border-box — the specified width covers border+padding, so
  // the content box is narrower and the total border box equals the width.
  Page page = Build("<body><div style=\"box-sizing: border-box; width: 200px; "
                    "padding: 10px; border: 2px solid\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 200.0f);           // border box == specified width
  EXPECT_FLOAT_EQ(div->content_width(), 176.0f); // 200 - 2*10 - 2*2
}

TEST(LayoutTest, BorderBoxHeightIncludesPaddingAndBorder)
{
  Page page = Build("<body><div style=\"box-sizing: border-box; height: 100px; "
                    "padding: 10px; border: 5px solid\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->height, 100.0f);
  EXPECT_FLOAT_EQ(div->content_height(), 70.0f); // 100 - 2*10 - 2*5
}

TEST(LayoutTest, BorderBoxPercentWidth)
{
  // width: 100% with border-box must not overflow the containing block.
  Page page = Build("<body><div style=\"box-sizing: border-box; width: 100%; "
                    "padding: 16px\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  // Body content width is 800 - 2*8 (UA body margin) = 784.
  EXPECT_FLOAT_EQ(div->width, 784.0f);
  EXPECT_FLOAT_EQ(div->content_width(), 752.0f);
}

TEST(LayoutTest, BorderBoxFlexItemKeepsBorderBox)
{
  // A flex item with border-box sizing and padding: its border-box main size
  // equals the resolved width; the content is narrower.
  Page page = Build("<body><div style=\"display: flex\">"
                    "<div id=\"a\" style=\"box-sizing: border-box; width: 150px; "
                    "padding: 10px\">x</div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  const LayoutBox* item = flex->children.empty() ? nullptr : flex->children[0].get();
  ASSERT_NE(item, nullptr);
  EXPECT_FLOAT_EQ(item->width, 150.0f);
  EXPECT_FLOAT_EQ(item->content_width(), 130.0f);
}

TEST(LayoutTest, ContentBoxDefaultStillWorks)
{
  // Default (content-box) behavior is unchanged.
  Page page = Build("<body><div style=\"width: 100px; padding: 5px\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 110.0f);
  EXPECT_FLOAT_EQ(div->content_width(), 100.0f);
}

TEST(LayoutTest, NowrapKeepsWordsOnOneLine)
{
  // white-space: nowrap — multiple words stay on a single line even when
  // they overflow the narrow box (the run is one unbreakable word).
  Page page = Build("<body><div style=\"width: 60px\"><span style=\"white-space: nowrap\">"
                    "alpha beta gamma</span></div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  // The <span>'s content flows into the div's line box; all three words must
  // be on the SAME line (one run set) rather than wrapped across lines.
  ASSERT_EQ(div->lines.size(), 1u);
  std::string joined;
  for (const TextRun& run : div->lines[0].runs) {
    joined += run.text;
    if (&run != &div->lines[0].runs.back())
      joined += ' ';
  }
  EXPECT_EQ(joined, "alpha beta gamma");
}

TEST(LayoutTest, NowrapCollapsesWhitespace)
{
  // nowrap collapses whitespace runs to a single space like normal.
  Page page = Build("<body><div style=\"width: 200px\"><span style=\"white-space: nowrap\">"
                    "alpha    beta\n\n gamma</span></div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->lines.size(), 1u);
  std::string joined;
  for (const TextRun& run : div->lines[0].runs) {
    joined += run.text;
    if (&run != &div->lines[0].runs.back())
      joined += ' ';
  }
  EXPECT_EQ(joined, "alpha beta gamma");
}

TEST(LayoutTest, AtomicBreaksUseCommonAncestorWhiteSpace)
{
  Page page = Build("<body><style>div{width:90px}i{display:inline-block;width:60px;"
                    "height:12px;white-space:normal}</style>"
                    "<div id=a style='white-space:nowrap'><span><i></i></span><i></i></div>"
                    "<div id=b><span style='white-space:pre'><i></i><i></i></span></div>"
                    "<div id=c><i></i><i style='white-space:nowrap'></i></div></body>");
  const LayoutBox* a = FindBox(*page.root, "#a", *page.doc);
  const LayoutBox* b = FindBox(*page.root, "#b", *page.doc);
  const LayoutBox* c = FindBox(*page.root, "#c", *page.doc);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);
  ASSERT_EQ(a->lines.size(), 1u);
  EXPECT_EQ(a->lines.front().boxes.size(), 2u);
  EXPECT_EQ(b->lines.size(), 1u);
  EXPECT_EQ(c->lines.size(), 2u);
}

TEST(LayoutTest, InlineBlockContributesConstrainedBorderBoxToParent)
{
  Page page = Build("<body><div id=row style='display:inline-block'>"
                    "<i style='display:inline-block;width:36px;height:20px'></i>"
                    "<a style='display:inline-block;box-sizing:border-box;min-width:90px;"
                    "margin:0 8px;padding:2px 12px;min-height:40px' id=link>X</a>"
                    "<b style='display:inline-block;width:100px;max-width:30px'></b>"
                    "</div></body>");
  const LayoutBox* row = FindControl(page, "#row");
  const LayoutBox* link = FindControl(page, "#link");
  ASSERT_NE(row, nullptr);
  ASSERT_NE(link, nullptr);
  EXPECT_FLOAT_EQ(row->width, 36 + 90 + 16 + 30);
  EXPECT_EQ(row->lines.size(), 1u);
  EXPECT_FLOAT_EQ(link->height, 40);
}

TEST(LayoutTest, NowrapAfterAtomicInlineBoxDoesNotWrapToSecondLine)
{
  // white-space: nowrap must overflow the line, never create a second one.
  // baidu.com's hot-search rows put the rank in an inline block before a
  // nowrap title; a too-wide title used to be flushed onto a second line and
  // then lost completely to the row's overflow:hidden / fixed height.
  Page page = Build("<body><div style=\"width: 100px\">"
                    "<span style=\"display:inline-block;width:40px;height:12px\"></span>"
                    "<span style=\"white-space:nowrap\">abcdefghijklmnopqrstuvwxyz</span>"
                    "</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->lines.size(), 1u);
  ASSERT_EQ(div->lines[0].boxes.size(), 1u);
  ASSERT_EQ(div->lines[0].runs.size(), 1u);
  EXPECT_EQ(div->lines[0].runs[0].text, "abcdefghijklmnopqrstuvwxyz");
  // The run starts after the atomic box and is allowed to overflow.
  EXPECT_GE(div->lines[0].runs[0].x, 40.0f);
  EXPECT_GT(div->lines[0].runs[0].width, 60.0f);
}

TEST(LayoutTest, ExplicitHeight)
{
  Page page = Build("<body><div style=\"height: 100px\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->height, 100.0f);
}

// CSS 2.2 §10.6.3: a definite height is the used height; taller content
// overflows (clipped or painted) instead of growing the box.  The old
// `max(content, specified)` made `height:60px; overflow:hidden` reserve its
// content height, which pushed baidu.com's page down by wrapped nav rows.
TEST(LayoutTest, ExplicitHeightIsNotGrownToFitTallerContent)
{
  Page page = Build("<body><div id=\"a\" style=\"height: 40px; overflow: hidden\">"
                    "<div style=\"height: 100px\">x</div></div>"
                    "<div id=\"b\" style=\"height: 10px\"></div></body>");
  const LayoutBox* a = FindBox(*page.root, "#a", *page.doc);
  ASSERT_NE(a, nullptr);
  EXPECT_FLOAT_EQ(a->height, 40.0f);
  const LayoutBox* b = FindBox(*page.root, "#b", *page.doc);
  ASSERT_NE(b, nullptr);
  EXPECT_FLOAT_EQ(b->y, a->y + 40.0f) << "the next sibling starts after the specified height";
}

TEST(LayoutTest, PercentWidth)
{
  Page page = Build("<body><div style=\"width: 50%\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  // 50% of body content width (784).
  EXPECT_FLOAT_EQ(div->width, 392.0f);
}

TEST(LayoutTest, CalcWidthResolves)
{
  // calc(100% - 32px) against the body content width (784).
  Page page = Build("<body><div style=\"width: calc(100% - 32px)\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 752.0f);
}

TEST(LayoutTest, MinWidthClampsToSmaller)
{
  // min(200px, calc(100% - 40px)): the calc term is 744, so 200 wins.
  Page page = Build("<body><div style=\"width: min(200px, calc(100% - 40px))\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 200.0f);
}

TEST(LayoutTest, MinWidthClampsToLarger)
{
  // min(1200px, calc(100% - 32px)): the calc term (752) is smaller, so it wins.
  Page page = Build("<body><div style=\"width: min(1200px, calc(100% - 32px))\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 752.0f);
}

TEST(LayoutTest, ClampWidth)
{
  // clamp(100px, 50%, 500px): 50% of 784 = 392, within [100, 500].
  Page page = Build("<body><div style=\"width: clamp(100px, 50%, 500px)\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 392.0f);
}

TEST(LayoutTest, AspectRatioDerivesHeight)
{
  // Definite width + auto height + aspect-ratio: 1 -> a square.
  Page page = Build("<body><div style=\"width: 150px; aspect-ratio: 1\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->width, 150.0f);
  EXPECT_FLOAT_EQ(div->height, 150.0f);
}

TEST(LayoutTest, AspectRatioRatioNonSquare)
{
  // aspect-ratio: 16/9 with a definite 160px width -> 90px height.
  Page page = Build("<body><div style=\"width: 160px; aspect-ratio: 16/9\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->height, 90.0f);
}

TEST(LayoutTest, ExplicitHeightBeatsAspectRatio)
{
  // An explicit height wins over aspect-ratio.
  Page page = Build("<body><div style=\"width: 150px; height: 40px; aspect-ratio: 1\">x</div>"
                    "</body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->height, 40.0f);
}

TEST(LayoutTest, InlineTextCreatesLines)
{
  Page page = Build("<body><p>hello world</p></body>");
  const LayoutBox* p = FindBox(*page.root, "p", *page.doc);
  ASSERT_NE(p, nullptr);
  ASSERT_FALSE(p->lines.empty());
  ASSERT_GE(p->lines[0].runs.size(), 1u);
  EXPECT_EQ(p->lines[0].runs[0].text, "hello");
  // Default font size 16 -> line height 19.2.
  EXPECT_FLOAT_EQ(p->lines[0].height, 19.2f);
}

TEST(LayoutTest, TextWrapsAtWordBoundary)
{
  // 100px content width fits one 16px-wide word per line at most.
  Page page = Build("<body><div style=\"width: 100px\">one two three four</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  ASSERT_GE(div->lines.size(), 2u); // wrapped into multiple lines
  EXPECT_LE(div->lines[0].runs.size(), 2u);
}

TEST(LayoutTest, WrappedHeadingLinesDoNotOverlap)
{
  // h1 is 2em = 32px; its line height must scale with the font size so that
  // wrapped lines stack without overlapping. (Regression: line-height was a
  // fixed 19.2px, so the 32px glyphs overlapped vertically.)
  Page page = Build("<body><h1>one two three</h1></body>", 120.0f);
  const LayoutBox* h1 = FindBox(*page.root, "h1", *page.doc);
  ASSERT_NE(h1, nullptr);
  ASSERT_GE(h1->lines.size(), 2u);
  EXPECT_FLOAT_EQ(h1->lines[0].height, 38.4f);
  const float first_bottom = h1->lines[0].runs[0].y + h1->lines[0].runs[0].font_size;
  EXPECT_GE(h1->lines[1].runs[0].y, first_bottom);
}

TEST(LayoutTest, DisplayNoneSkipped)
{
  Page page = Build("<body><div>visible</div><div style=\"display:none\">hidden</div></body>");
  const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
  ASSERT_NE(body, nullptr);
  ASSERT_EQ(body->children.size(), 1u);
  EXPECT_EQ(body->children[0]->element->tag_name(), "div");
}

TEST(LayoutTest, InlineElementStyleAppliesToText)
{
  Page page = Build("<body><p>a <span style=\"color: #ff0000\">b</span> c</p></body>");
  const LayoutBox* p = FindBox(*page.root, "p", *page.doc);
  ASSERT_NE(p, nullptr);
  ASSERT_FALSE(p->lines.empty());
  // Find the red run.
  bool found_red = false;
  for (const Line& line : p->lines) {
    for (const TextRun& run : line.runs) {
      if (run.text == "b" && run.color.r == 255 && run.color.g == 0) {
        found_red = true;
      }
    }
  }
  EXPECT_TRUE(found_red);
}

TEST(LayoutTest, RelativePositionShift)
{
  Page page = Build("<body><div style=\"position: relative; top: 10px; left: 5px\">x</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  EXPECT_FLOAT_EQ(div->y, 8.0f + 10.0f); // body content y (8) + offset
}

TEST(LayoutTest, BrForcesLineBreak)
{
  Page page = Build("<body><p>one<br>two</p></body>");
  const LayoutBox* p = FindBox(*page.root, "p", *page.doc);
  ASSERT_NE(p, nullptr);
  ASSERT_GE(p->lines.size(), 2u);
  EXPECT_EQ(p->lines[0].runs[0].text, "one");
  EXPECT_EQ(p->lines[1].runs[0].text, "two");
  // The second line sits below the first.
  EXPECT_GT(p->lines[1].runs[0].y, p->lines[0].runs[0].y);
}

TEST(LayoutTest, ConsecutiveBrProduceEmptyLines)
{
  Page page = Build("<body><p>a<br><br>b</p></body>");
  const LayoutBox* p = FindBox(*page.root, "p", *page.doc);
  ASSERT_NE(p, nullptr);
  // a | (empty) | b: three lines, the middle one has no runs.
  ASSERT_GE(p->lines.size(), 3u);
  EXPECT_EQ(p->lines[0].runs.size(), 1u);
  EXPECT_EQ(p->lines[1].runs.size(), 0u);
  EXPECT_GT(p->lines[1].height, 0.0f);
  EXPECT_EQ(p->lines[2].runs[0].text, "b");
  // Total height includes the empty line.
  EXPECT_GT(p->height, p->lines[0].height + p->lines[1].height);
}

TEST(LayoutTest, LeadingBrEndsAnEmptyLine)
{
  Page page = Build("<body><div style='line-height:24px'><br>text</div></body>");
  const auto* box = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(box, nullptr);
  ASSERT_EQ(box->lines.size(), 2u);
  EXPECT_TRUE(box->lines.front().runs.empty());
  EXPECT_FLOAT_EQ(box->lines.front().height, 24.0f);
  ASSERT_EQ(box->lines.back().runs.size(), 1u);
  EXPECT_GE(box->lines.back().runs.front().y, box->y + 24.0f);
}

TEST(LayoutTest, TrailingBrEndsTheCurrentLineWithoutAddingAnother)
{
  Page page = Build("<body><div><img width=48 height=32><br><br></div><p>text<br></p></body>");
  const auto* box = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(box, nullptr);
  ASSERT_EQ(box->lines.size(), 2u);
  EXPECT_EQ(box->lines.front().boxes.size(), 1u);
  EXPECT_TRUE(box->lines.back().boxes.empty());
  EXPECT_FLOAT_EQ(box->height, box->lines.front().height + box->lines.back().height);
  const auto* text = FindBox(*page.root, "p", *page.doc);
  ASSERT_NE(text, nullptr);
  EXPECT_EQ(text->lines.size(), 1u);
}

TEST(LayoutTest, PreservedNewlinesKeepBlankLinesAndEndAtTheLastBreak)
{
  for (const std::string mode : {"pre", "pre-wrap", "pre-line"}) {
    SCOPED_TRACE(mode);
    Page page =
        Build("<body><div style='white-space:" + mode + "'>\nfirst\n\nlast\r\n</div></body>");
    const auto* box = FindBox(*page.root, "div", *page.doc);
    ASSERT_NE(box, nullptr);
    ASSERT_EQ(box->lines.size(), 4u);
    EXPECT_TRUE(box->lines[0].runs.empty());
    EXPECT_TRUE(box->lines[2].runs.empty());
    EXPECT_GT(box->lines[2].height, 0.0f);
    ASSERT_EQ(box->lines[3].runs.size(), 1u);
    EXPECT_EQ(box->lines[3].runs.front().text, "last");
  }
}

TEST(LayoutTest, BrInsideInlineElement)
{
  // <br> nested in an inline element still breaks the line.
  Page page = Build("<body><p>a<span>b<br>c</span>d</p></body>");
  const LayoutBox* p = FindBox(*page.root, "p", *page.doc);
  ASSERT_NE(p, nullptr);
  ASSERT_GE(p->lines.size(), 2u);
  EXPECT_EQ(p->lines[0].runs.size(), 2u); // "a" + "b"
  EXPECT_EQ(p->lines[1].runs.size(), 2u); // "c" + "d"
}

TEST(LayoutTest, BoldAndItalicReachTextRuns)
{
  Page page = Build("<body><p><b>bold</b> <i>italic</i> <em>em</em> plain</p></body>");
  const LayoutBox* p = FindBox(*page.root, "p", *page.doc);
  ASSERT_NE(p, nullptr);
  ASSERT_GE(p->lines.size(), 1u);
  // Runs: "bold" (700), "italic" (italic), "em" (italic), "plain" (400).
  bool saw_bold = false;
  bool saw_italic = false;
  bool saw_plain = false;
  for (const TextRun& run : p->lines[0].runs) {
    if (run.text == "bold") {
      EXPECT_EQ(run.font_weight, 700);
      saw_bold = true;
    } else if (run.text == "italic" || run.text == "em") {
      EXPECT_TRUE(run.font_italic);
      saw_italic = true;
    } else if (run.text == "plain") {
      EXPECT_EQ(run.font_weight, 400);
      EXPECT_FALSE(run.font_italic);
      saw_plain = true;
    }
  }
  EXPECT_TRUE(saw_bold);
  EXPECT_TRUE(saw_italic);
  EXPECT_TRUE(saw_plain);
}

TEST(LayoutTest, ImageBoxSizing)
{
  // Fake provider with a 100x50 intrinsic image.
  struct FakeProvider : public layout::ImageProvider
  {
    image::Image img;
    FakeProvider()
    {
      img.width = 100;
      img.height = 50;
    }
    const image::Image* Find(const dom::Element&) const override
    {
      return &img;
    }
  };

  const auto build = [](const layout::ImageProvider* provider, std::string_view html) {
    auto doc = html::Parser(html).Parse();
    style::StyleEngine styles;
    styles.ApplyStyles(*doc);
    layout::LayoutEngine engine(styles, nullptr, provider);
    std::unique_ptr<LayoutBox> root = engine.BuildLayoutTree(*doc, 800);
    return std::make_pair(std::move(doc), std::move(root));
  };
  const auto img_box = [](const std::unique_ptr<dom::Document>& doc,
                          const std::unique_ptr<LayoutBox>& root) -> const InlineBox* {
    // The <img> is an atomic inline box in the body's first line.
    const LayoutBox* body = FindBox(*root, "body", *doc);
    if (body == nullptr || body->lines.empty() || body->lines[0].boxes.empty()) {
      return nullptr;
    }
    return &body->lines[0].boxes[0];
  };

  FakeProvider provider;

  // Intrinsic size used when nothing is specified.
  {
    auto [doc, root] = build(&provider, "<body><img></body>");
    const InlineBox* box = img_box(doc, root);
    ASSERT_NE(box, nullptr);
    EXPECT_FLOAT_EQ(box->width, 100.0f);
    EXPECT_FLOAT_EQ(box->height, 50.0f);
  }

  // Explicit width keeps the aspect ratio.
  {
    auto [doc, root] = build(&provider, "<body><img style=\"width: 200px\"></body>");
    const InlineBox* box = img_box(doc, root);
    ASSERT_NE(box, nullptr);
    EXPECT_FLOAT_EQ(box->width, 200.0f);
    EXPECT_FLOAT_EQ(box->height, 100.0f);
  }

  // Both dimensions specified win.
  {
    auto [doc, root] = build(&provider, "<body><img style=\"width: 40px; height: 30px\"></body>");
    const InlineBox* box = img_box(doc, root);
    ASSERT_NE(box, nullptr);
    EXPECT_FLOAT_EQ(box->width, 40.0f);
    EXPECT_FLOAT_EQ(box->height, 30.0f);
  }

  // Presentational width attribute acts as a fallback.
  {
    auto [doc, root] = build(&provider, "<body><img width=\"20\"></body>");
    const InlineBox* box = img_box(doc, root);
    ASSERT_NE(box, nullptr);
    EXPECT_FLOAT_EQ(box->width, 20.0f);
    EXPECT_FLOAT_EQ(box->height, 10.0f);
  }

  // No provider: image boxes collapse to zero.
  {
    auto [doc, root] = build(nullptr, "<body><img></body>");
    const InlineBox* box = img_box(doc, root);
    ASSERT_NE(box, nullptr);
    EXPECT_FLOAT_EQ(box->width, 0.0f);
    EXPECT_FLOAT_EQ(box->height, 0.0f);
  }
}

TEST(LayoutTest, InlineImageFlowsWithText)
{
  // <img> between text runs must share a line (no forced break).
  struct FakeProvider : public layout::ImageProvider
  {
    image::Image img;
    FakeProvider()
    {
      img.width = 20;
      img.height = 20;
    }
    const image::Image* Find(const dom::Element&) const override
    {
      return &img;
    }
  };
  FakeProvider provider;
  auto doc = html::Parser("<body><p>a<img>b</p></body>").Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles, nullptr, &provider);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* p = FindBox(*root, "p", *doc);
  ASSERT_NE(p, nullptr);
  ASSERT_GE(p->lines.size(), 1u);
  ASSERT_EQ(p->lines[0].boxes.size(), 1u);
  // One line holds "a", the image, then "b" in that order.
  ASSERT_GE(p->lines[0].runs.size(), 2u);
  EXPECT_EQ(p->lines[0].runs[0].text, "a");
  EXPECT_EQ(p->lines[0].runs.back().text, "b");
  const InlineBox& img = p->lines[0].boxes[0];
  EXPECT_FLOAT_EQ(img.width, 20.0f);
  EXPECT_FLOAT_EQ(img.height, 20.0f);
  // The image sits horizontally after "a" and before "b".
  EXPECT_GT(img.x, p->lines[0].runs[0].x);
  EXPECT_LT(img.x, p->lines[0].runs.back().x);
}

TEST(LayoutTest, ImageInTableCellTranslatedToSlot)
{
  // Regression: an <img> inside a table cell is laid out at a local origin and
  // then translated to its grid slot; the InlineBox must move with the cell
  // (it used to stay at the local y, overlapping earlier content).
  struct FakeProvider : public layout::ImageProvider
  {
    image::Image img;
    FakeProvider()
    {
      img.width = 20;
      img.height = 20;
    }
    const image::Image* Find(const dom::Element&) const override
    {
      return &img;
    }
  };
  FakeProvider provider;
  auto doc = html::Parser("<body><table><tr><td><img></td></tr></table></body>").Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles, nullptr, &provider);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* td = FindBox(*root, "td", *doc);
  ASSERT_NE(td, nullptr);
  ASSERT_GE(td->lines.size(), 1u);
  ASSERT_GE(td->lines[0].boxes.size(), 1u);
  const InlineBox& img = td->lines[0].boxes[0];
  // The image sits at the cell's content origin (body margin offset), not the
  // local (0,0) it was measured at.
  EXPECT_FLOAT_EQ(img.y, td->content_y());
}

TEST(LayoutTest, AbsolutePositioningAgainstRelativeAncestor)
{
  // An absolutely positioned child is placed against its nearest positioned
  // ancestor's padding box using bottom/right offsets.
  auto doc = html::Parser("<body><div style=\"position:relative;width:200px;height:100px\">"
                          "<div style=\"position:absolute;bottom:10px;right:15px\">x</div>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* rel = FindBox(*root, "div", *doc);
  ASSERT_NE(rel, nullptr);
  ASSERT_EQ(rel->positioned_children.size(), 1u);
  const LayoutBox* abs = rel->positioned_children[0].get();
  EXPECT_FLOAT_EQ(abs->x, rel->content_x() + rel->content_width() - 15.0f - abs->width);
  EXPECT_FLOAT_EQ(abs->y, rel->content_y() + rel->content_height() - 10.0f - abs->height);
}

// position: fixed anchors to the initial containing block (the viewport),
// NOT to the positioned ancestor (CSS 2.2 §10.1): right:10px resolves against
// the viewport width even inside an offset relative container.
TEST(LayoutTest, FixedAnchorsToTheViewport)
{
  auto doc = html::Parser("<body><div style=\"position:relative;left:100px;top:50px;"
                          "width:300px;height:200px\">"
                          "<div id=\"fx\" style=\"position:fixed;right:10px;top:5px;width:40px;"
                          "height:20px\">x</div></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800, 600);

  const LayoutBox* rel = FindBox(*root, "div", *doc);
  ASSERT_NE(rel, nullptr);
  ASSERT_EQ(rel->positioned_children.size(), 1u);
  const LayoutBox* fixed = rel->positioned_children[0].get();
  // Viewport coords: x = 800 - 10 - 40, y = 5 (not relative to the shifted
  // relative container).
  EXPECT_FLOAT_EQ(fixed->x, 750.0f);
  EXPECT_FLOAT_EQ(fixed->y, 5.0f);
}

// bottom:0 on a fixed box fills to the viewport bottom (the viewport height
// is its containing block height).
TEST(LayoutTest, FixedBottomFillsToTheViewport)
{
  auto doc = html::Parser("<body><div id=\"fx\" style=\"position:fixed;left:0;right:0;top:0;"
                          "bottom:0;height:auto;background:#ccc\">x</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800, 600);

  const LayoutBox* body = FindBox(*root, "body", *doc);
  ASSERT_NE(body, nullptr);
  ASSERT_EQ(body->positioned_children.size(), 1u);
  const LayoutBox* fixed = body->positioned_children[0].get();
  EXPECT_FLOAT_EQ(fixed->x, 0.0f);
  EXPECT_FLOAT_EQ(fixed->y, 0.0f);
  EXPECT_FLOAT_EQ(fixed->width, 800.0f);
  EXPECT_FLOAT_EQ(fixed->height, 600.0f);
}

TEST(LayoutTest, AbsoluteUsesNearestPositionedAncestor)
{
  // The containing block is the nearest positioned ancestor, skipping a
  // static intermediate div.
  auto doc = html::Parser("<body><div style=\"position:relative;width:300px\">"
                          "<div><div style=\"position:absolute;left:20px;top:5px\">x</div></div>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* rel = FindBox(*root, "div", *doc);
  ASSERT_NE(rel, nullptr);
  // The static intermediate div has one in-flow child which itself holds the
  // absolutely positioned box.
  ASSERT_EQ(rel->children.size(), 1u);
  const LayoutBox* mid = rel->children[0].get();
  ASSERT_EQ(mid->positioned_children.size(), 1u);
  const LayoutBox* abs = mid->positioned_children[0].get();
  EXPECT_FLOAT_EQ(abs->x, rel->content_x() + 20.0f);
  EXPECT_FLOAT_EQ(abs->y, rel->content_y() + 5.0f);
}

TEST(LayoutTest, ResponsiveImagesRespectSizeLimitsAndIntrinsicRatio)
{
  struct Images : ImageProvider
  {
    image::Image image;
    const neko::image::Image* Find(const dom::Element&) const override
    {
      return &image;
    }
  } images;
  images.image.width = 1024;
  images.image.height = 512;
  auto doc = html::Parser(R"HTML(
    <style>
      div { width: 160px }
      img { max-width: 100%; height: auto }
    </style>
    <div id="inline"><img></div>
    <div id="block"><img style="display:block;width:400px"></div>
    <div id="tall"><img style="max-height:60px"></div>
    <div id="fixed"><img style="width:250px;height:75px"></div>
    <div id="small"><img style="width:64px"></div>
    <div id="padded"><img style="width:100%;box-sizing:border-box;padding:10px"></div>
    <div id="bounded"><img style="box-sizing:border-box;padding:10px"></div>
    <div id="min"><img style="min-width:180px"></div>)HTML")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  LayoutEngine engine(styles, nullptr, &images);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const auto check = [&](std::string_view selector, float width, float height) {
    const LayoutBox* box = FindBox(*root, selector, *doc);
    ASSERT_NE(box, nullptr);
    ASSERT_EQ(box->lines.size(), 1u);
    ASSERT_EQ(box->lines.front().boxes.size(), 1u);
    const InlineBox& img = box->lines.front().boxes.front();
    EXPECT_FLOAT_EQ(img.width, width) << selector;
    EXPECT_FLOAT_EQ(img.height, height) << selector;
  };
  check("#inline", 160, 80);
  check("#tall", 120, 60);
  check("#fixed", 160, 75);
  check("#small", 64, 32);
  // The 160px border box contains a 140x70 image plus padding.
  check("#padded", 160, 90);
  check("#bounded", 160, 90);
  check("#min", 180, 90);
  const auto* block = FindBox(*root, "#block img", *doc);
  ASSERT_NE(block, nullptr);
  EXPECT_FLOAT_EQ(block->width, 160);
  EXPECT_FLOAT_EQ(block->height, 80);
}

// kaom.net min_z_sinotibetan.php: the hero <img style="width: 100%;
// display: block"> is laid out with a percentage width and must derive its
// height from the intrinsic ratio (the rendered page stretched it vertically).
TEST(LayoutTest, PercentWidthImageKeepsAspectRatio)
{
  struct FakeProvider : public layout::ImageProvider
  {
    image::Image img;
    FakeProvider()
    {
      img.width = 100;
      img.height = 50;
    }
    const image::Image* Find(const dom::Element&) const override
    {
      return &img;
    }
  };
  FakeProvider provider;
  auto doc = html::Parser("<body style=\"margin:0\"><div style=\"width: 400px\">"
                          "<img style=\"width: 100%; display: block\"></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles, nullptr, &provider);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->children.size(), 1u);
  const LayoutBox* img = div->children[0].get();
  EXPECT_FLOAT_EQ(img->width, 400.0f);
  // 2:1 intrinsic ratio -> height 200, not the intrinsic 50 and not a square.
  EXPECT_FLOAT_EQ(img->height, 200.0f);
}

// kaom.net min_z_sinotibetan.php: <img style="height: 48px"> with an auto
// width must derive the width from the intrinsic ratio (523x119 -> ~211 px).
TEST(LayoutTest, FixedHeightImageKeepsAspectRatio)
{
  struct FakeProvider : public layout::ImageProvider
  {
    image::Image img;
    FakeProvider()
    {
      img.width = 523;
      img.height = 119;
    }
    const image::Image* Find(const dom::Element&) const override
    {
      return &img;
    }
  };
  FakeProvider provider;
  auto doc = html::Parser("<body style=\"margin:0\">"
                          "<img style=\"height: 48px\"></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles, nullptr, &provider);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* body = FindBox(*root, "body", *doc);
  ASSERT_NE(body, nullptr);
  ASSERT_FALSE(body->lines.empty());
  ASSERT_FALSE(body->lines[0].boxes.empty());
  const InlineBox& img = body->lines[0].boxes[0];
  EXPECT_FLOAT_EQ(img.height, 48.0f);
  EXPECT_NEAR(img.width, 48.0f * 523.0f / 119.0f, 0.5f);
}

TEST(LayoutTest, LeadingWhitespaceDoesNotShiftInlineImage)
{
  // HTML source indentation (newline + spaces) before an <img> must collapse
  // to nothing, not become an inline space that shifts the image right.
  struct FakeProvider : public layout::ImageProvider
  {
    image::Image img;
    FakeProvider()
    {
      img.width = 20;
      img.height = 20;
    }
    const image::Image* Find(const dom::Element&) const override
    {
      return &img;
    }
  };
  FakeProvider provider;
  auto doc = html::Parser("<body><div>\n    <img>\n</div></body>").Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles, nullptr, &provider);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_GE(div->lines.size(), 1u);
  ASSERT_GE(div->lines[0].boxes.size(), 1u);
  const InlineBox& img = div->lines[0].boxes[0];
  EXPECT_FLOAT_EQ(img.x, div->content_x());
}

TEST(LayoutTest, AbsoluteShrinkToFitExcludesInset)
{
  // A left inset constrains the shrink-to-fit available width (CSS2.2 §10.3.7
  // case 3): the box must not overflow the containing block's right edge.
  auto doc = html::Parser("<body><div style=\"position:relative;width:300px\">"
                          "<div style=\"position:absolute;left:10px\">"
                          "some quite long text that would otherwise overflow</div>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* rel = FindBox(*root, "div", *doc);
  ASSERT_NE(rel, nullptr);
  ASSERT_EQ(rel->positioned_children.size(), 1u);
  const LayoutBox* abs = rel->positioned_children[0].get();
  // Right edge stays within the containing block's content box.
  EXPECT_LE(abs->x + abs->width, rel->content_x() + rel->content_width() + 0.5f);
}

TEST(LayoutTest, AbsoluteShrinkToFitCollapsesWhitespace)
{
  // Source indentation inside the element must not inflate shrink-to-fit.
  auto doc = html::Parser("<body><div style=\"position:relative;width:300px\">"
                          "<div style=\"position:absolute;left:0px\">\n      abc\n    </div>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);

  const LayoutBox* rel = FindBox(*root, "div", *doc);
  ASSERT_NE(rel, nullptr);
  ASSERT_EQ(rel->positioned_children.size(), 1u);
  const LayoutBox* abs = rel->positioned_children[0].get();
  // "abc" in the monospace fallback is 3 * 16 = 48px; indentation adds nothing.
  EXPECT_FLOAT_EQ(abs->width, 48.0f);
}

TEST(LayoutTest, NestedBlockHeightInherits)
{
  Page page = Build("<body><div><div>text</div></div></body>");
  const LayoutBox* outer = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(outer, nullptr);
  ASSERT_EQ(outer->children.size(), 1u);
  const LayoutBox* inner = outer->children[0].get();
  // outer height = inner height (both content-based).
  EXPECT_FLOAT_EQ(outer->height, inner->height);
}

TEST(LayoutTest, RealFontAdvancesWhenFontProvided)
{
  // Skip unless a system font exists (any desktop has one).
  if (graphics::FindSystemFonts(graphics::GenericFamily::kSansSerif).empty()) {
    GTEST_SKIP() << "no system sans-serif font available";
  }
  graphics::FontRegistry registry;

  // Same HTML, laid out with and without a font registry.
  struct Built
  {
    std::unique_ptr<dom::Document> doc;
    std::unique_ptr<LayoutBox> root;
  };
  const auto build = [&](const graphics::FontRegistry* fonts) -> Built {
    auto doc = html::Parser("<body><p>hello</p></body>").Parse();
    style::StyleEngine styles;
    styles.ApplyStyles(*doc);
    layout::LayoutEngine engine(styles, fonts);
    std::unique_ptr<LayoutBox> root = engine.BuildLayoutTree(*doc, 800);
    return Built{std::move(doc), std::move(root)};
  };
  Built monospace = build(nullptr);
  Built real = build(&registry);

  const auto hello_width = [](const Built& built) {
    const LayoutBox* p_box = FindBox(*built.root, "p", *built.doc);
    EXPECT_NE(p_box, nullptr);
    return p_box->lines[0].runs[0].width;
  };
  const float monospace_width = hello_width(monospace);
  const float real_width = hello_width(real);

  // Monospace fallback: 5 chars * 16px.
  EXPECT_FLOAT_EQ(monospace_width, 80.0f);
  // Real advances are nonzero and narrower than the monospace model for a
  // proportional font.
  EXPECT_GT(real_width, 0.0f);
  EXPECT_LT(real_width, 80.0f);
}

TEST(LayoutTest, TableCellsAreSideBySide)
{
  Page page = Build("<body><table><tr><td>A</td><td>B</td></tr>"
                    "<tr><td>C</td><td>D</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_EQ(table->children.size(), 2u); // two rows

  const LayoutBox* row0 = table->children[0].get();
  const LayoutBox* row1 = table->children[1].get();
  ASSERT_EQ(row0->children.size(), 2u);
  ASSERT_EQ(row1->children.size(), 2u);

  // Cells in a row share the same top and sit side by side.
  EXPECT_FLOAT_EQ(row0->children[0]->y, row0->children[1]->y);
  EXPECT_FLOAT_EQ(row0->children[0]->x, 8.0f); // body content x
  EXPECT_GT(row0->children[1]->x, row0->children[0]->x);
  // The second row is below the first.
  EXPECT_GT(row1->y, row0->y);
}

TEST(LayoutTest, TableExplicitCellWidthFixesColumn)
{
  Page page = Build("<body><table style=\"width: 400px\"><tr>"
                    "<td style=\"width: 100px\">A</td><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_EQ(table->children.size(), 1u);

  const LayoutBox* row = table->children[0].get();
  ASSERT_EQ(row->children.size(), 2u);
  // First column is fixed at 100px; the second takes the remaining 300px.
  EXPECT_FLOAT_EQ(row->children[0]->width, 100.0f);
  EXPECT_FLOAT_EQ(row->children[1]->width, 300.0f);
}

TEST(LayoutTest, AutoTableReservesPercentageColumnsAroundAnIntrinsicControl)
{
  constexpr std::string_view html =
      "<body style='margin:0'><center><form><table><tr>"
      "<td width='25%'>A</td><td align=center nowrap>"
      "<input style='box-sizing:border-box;width:240px'></td>"
      "<td width='25%' align=left>More</td></tr></table></form></center></body>";
  for (float viewport : {800.0f, 320.0f}) {
    SCOPED_TRACE(viewport);
    Page page = Build(html, viewport);
    const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
    const LayoutBox* field = FindControl(page, "input");
    ASSERT_NE(table, nullptr);
    ASSERT_NE(field, nullptr);
    ASSERT_EQ(table->children.size(), 1u);
    const auto& cells = table->children.front()->children;
    ASSERT_EQ(cells.size(), 3u);
    EXPECT_FLOAT_EQ(table->width, viewport == 800.0f ? 480.0f : 320.0f);
    EXPECT_FLOAT_EQ(table->x + table->width / 2, viewport / 2);
    EXPECT_FLOAT_EQ(cells[1]->width, 240);
    EXPECT_FLOAT_EQ(cells[2]->x, cells[1]->x + field->width);
    EXPECT_FLOAT_EQ(cells[2]->x + cells[2]->width, table->x + table->width);
    if (viewport == 800.0f) {
      EXPECT_FLOAT_EQ(cells[0]->width, 120);
      EXPECT_FLOAT_EQ(cells[2]->width, 120);
      EXPECT_FLOAT_EQ(field->x + field->width / 2, viewport / 2);
    } else {
      ASSERT_FALSE(cells[2]->lines.empty());
      ASSERT_FALSE(cells[2]->lines.front().runs.empty());
      EXPECT_GE(cells[2]->width, cells[2]->lines.front().runs.front().width);
    }
  }
}

TEST(LayoutTest, ExcessPercentageRequestsDoNotOverflowTheTable)
{
  Page page = Build("<body style='margin:0'><table width=400><tr>"
                    "<td id=a width='75%'></td><td id=b width='80%'></td></tr>"
                    "</table></body>");
  const LayoutBox* a = FindBox(*page.root, "#a", *page.doc);
  const LayoutBox* b = FindBox(*page.root, "#b", *page.doc);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_FLOAT_EQ(a->width, 300);
  EXPECT_FLOAT_EQ(b->x, 300);
  EXPECT_FLOAT_EQ(b->width, 100);
}

TEST(LayoutTest, TableColumnWidthsIncludeCellPaddingOnce)
{
  Page page = Build("<body style='margin:0'><table width='50%'><tr>"
                    "<td id=a style='width:25%;padding:0 8px;box-sizing:border-box'>A</td>"
                    "<td id=b width=80>B</td><td id=c>C</td></tr></table></body>");
  const LayoutBox* a = FindBox(*page.root, "#a", *page.doc);
  const LayoutBox* b = FindBox(*page.root, "#b", *page.doc);
  const LayoutBox* c = FindBox(*page.root, "#c", *page.doc);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);
  EXPECT_FLOAT_EQ(a->width, 100);
  EXPECT_FLOAT_EQ(b->width, 80);
  EXPECT_FLOAT_EQ(b->x, a->x + a->width);
  EXPECT_FLOAT_EQ(c->x, b->x + b->width);
  EXPECT_FLOAT_EQ(c->x + c->width, 400);
}

TEST(LayoutTest, TableColspanSpansColumns)
{
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<tr><td colspan=\"2\">wide</td></tr>"
                    "<tr><td style=\"width: 100px\">A</td><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_EQ(table->children.size(), 2u);

  const LayoutBox* row0 = table->children[0].get();
  const LayoutBox* row1 = table->children[1].get();
  ASSERT_EQ(row0->children.size(), 1u); // one spanning cell
  ASSERT_EQ(row1->children.size(), 2u);
  // The colspan cell spans the full table width (both columns).
  EXPECT_FLOAT_EQ(row0->children[0]->width, 400.0f);
  // Second row: fixed 100px column + 300px remainder.
  EXPECT_FLOAT_EQ(row1->children[0]->width, 100.0f);
  EXPECT_FLOAT_EQ(row1->children[1]->width, 300.0f);
}

TEST(LayoutTest, TableRowspanZeroSpansToEnd)
{
  // rowspan="0" means "span the remaining rows of the row group" (WHATWG HTML
  // tables.html); with a single flattened group that is the rest of the table.
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<tr><td rowspan=\"0\">X</td><td>A</td></tr>"
                    "<tr><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_EQ(table->children.size(), 2u);

  const LayoutBox* row0 = table->children[0].get();
  const LayoutBox* row1 = table->children[1].get();
  ASSERT_EQ(row0->children.size(), 2u); // X (rowspan to end) + A
  ASSERT_EQ(row1->children.size(), 1u); // B (X continues)
  // X spans both rows.
  EXPECT_FLOAT_EQ(row0->children[0]->height, row0->height + row1->height);
}

TEST(LayoutTest, TableRowspanZeroStopsAtRowGroupEnd)
{
  // rowspan="0" spans only to the end of its own row group.  The <thead> cell
  // must NOT grow through the <tbody> rows.
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<thead><tr><td rowspan=\"0\">H</td></tr></thead>"
                    "<tbody><tr><td>A</td></tr><tr><td>B</td></tr></tbody>"
                    "</table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_EQ(table->children.size(), 3u); // thead row + 2 tbody rows

  const LayoutBox* row0 = table->children[0].get(); // thead
  const LayoutBox* row1 = table->children[1].get(); // tbody
  const LayoutBox* row2 = table->children[2].get(); // tbody
  ASSERT_EQ(row0->children.size(), 1u);             // H
  ASSERT_EQ(row1->children.size(), 1u);             // A
  ASSERT_EQ(row2->children.size(), 1u);             // B
  // H spans only the thead row (its own group), not the whole table.
  EXPECT_FLOAT_EQ(row0->children[0]->height, row0->height);
}

TEST(LayoutTest, TableRowspanZeroImplicitGroup)
{
  // Consecutive anonymous <tr> children form one implicit row group, so
  // rowspan="0" spans all of them.
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<tr><td rowspan=\"0\">X</td></tr>"
                    "<tr><td>A</td></tr>"
                    "<tr><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_EQ(table->children.size(), 3u);

  const LayoutBox* row0 = table->children[0].get();
  const LayoutBox* row1 = table->children[1].get();
  const LayoutBox* row2 = table->children[2].get();
  ASSERT_EQ(row0->children.size(), 1u); // X
  // X occupies the first column across all three rows; A/B land in column 1.
  EXPECT_FLOAT_EQ(row0->children[0]->height, row0->height + row1->height + row2->height);
  ASSERT_EQ(row1->children.size(), 1u);
  ASSERT_EQ(row2->children.size(), 1u);
}

TEST(LayoutTest, TableColspanClampsAboveThousand)
{
  // colspan above 1000 clamps to 1000 (WHATWG tables.html); the single
  // spanning cell then covers the whole 400px table.
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<tr><td colspan=\"1001\">wide</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  const LayoutBox* row = table->children[0].get();
  ASSERT_EQ(row->children.size(), 1u);
  // 1000 columns of 0.4px accumulate float error, so allow a small tolerance.
  EXPECT_NEAR(row->children[0]->width, 400.0f, 0.05f);
}

TEST(LayoutTest, TableColspanIgnoresTrailingText)
{
  // colspan="2abc" parses as 2 (trailing non-digits are ignored).
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<tr><td colspan=\"2abc\">wide</td></tr>"
                    "<tr><td style=\"width: 100px\">A</td><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  const LayoutBox* row0 = table->children[0].get();
  const LayoutBox* row1 = table->children[1].get();
  ASSERT_EQ(row0->children.size(), 1u);
  ASSERT_EQ(row1->children.size(), 2u);
  // The spanning cell covers both columns.
  EXPECT_FLOAT_EQ(row0->children[0]->width, 400.0f);
  EXPECT_FLOAT_EQ(row1->children[0]->width, 100.0f);
  EXPECT_FLOAT_EQ(row1->children[1]->width, 300.0f);
}

TEST(LayoutTest, TableInvalidSpanFallsBackToOne)
{
  // A leading non-digit (colspan="x2") is an invalid non-negative integer, so
  // the span falls back to 1: the cell covers only the first column.
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<tr><td colspan=\"x2\">narrow</td></tr>"
                    "<tr><td style=\"width: 100px\">A</td><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  const LayoutBox* row0 = table->children[0].get();
  ASSERT_EQ(row0->children.size(), 1u);
  EXPECT_FLOAT_EQ(row0->children[0]->width, 100.0f);
}

TEST(LayoutTest, TableRowspanSpansRows)
{
  Page page = Build("<body><table style=\"width: 400px\">"
                    "<tr><td rowspan=\"2\">tall</td><td>R</td></tr>"
                    "<tr><td>S</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_EQ(table->children.size(), 2u);

  const LayoutBox* row0 = table->children[0].get();
  const LayoutBox* row1 = table->children[1].get();
  ASSERT_EQ(row0->children.size(), 2u); // rowspan cell + R
  ASSERT_EQ(row1->children.size(), 1u); // S (rowspan cell continues)
  // The rowspan cell's height spans both rows.
  EXPECT_FLOAT_EQ(row0->children[0]->height, row0->height + row1->height);
  // S sits in the second row, below the first.
  EXPECT_GT(row1->children[0]->y, row0->y);
}

TEST(LayoutTest, InlineBlockExplicitSizeIsAtomicBox)
{
  // An inline-block with explicit size is an atomic inline box on its line.
  auto doc = html::Parser("<body><p>a<span style=\"display:inline-block;width:50px;height:30px\">b"
                          "</span>c</p></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* p = FindBox(*root, "p", *doc);
  ASSERT_NE(p, nullptr);
  ASSERT_GE(p->lines.size(), 1u);
  ASSERT_EQ(p->lines[0].boxes.size(), 1u);
  dom::Element* el = dom::QuerySelector(*doc, "span");
  ASSERT_NE(el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* block = FindInlineBlock(*root, el, holder);
  ASSERT_NE(block, nullptr);
  ASSERT_NE(holder, nullptr);
  EXPECT_FLOAT_EQ(holder->width, 50.0f);
  EXPECT_FLOAT_EQ(holder->height, 30.0f);
  EXPECT_FLOAT_EQ(block->width, 50.0f);
  EXPECT_FLOAT_EQ(block->height, 30.0f);
  // It flows between the text runs "a" and "c" on the same line.
  ASSERT_GE(p->lines[0].runs.size(), 2u);
  EXPECT_EQ(p->lines[0].runs[0].text, "a");
  EXPECT_EQ(p->lines[0].runs.back().text, "c");
}

TEST(LayoutTest, InlineBlockShrinkToFitWidth)
{
  // Auto width: inline-block wraps its content (preferred/max-content width).
  auto doc = html::Parser("<body><div style=\"width:600px\">"
                          "<span style=\"display:inline-block\">hello world</span></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  dom::Element* el = dom::QuerySelector(*doc, "span");
  ASSERT_NE(el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* block = FindInlineBlock(*root, el, holder);
  ASSERT_NE(block, nullptr);
  EXPECT_GT(block->width, 0.0f);
  EXPECT_LT(block->width, 600.0f); // does not fill the container
}

// An inline-block's specified width and its margins are part of the outer size
// it contributes to its parent's intrinsic width (CSS Sizing 1 §5.2).  Both
// were dropped, so an empty `inline-block { width: 58px; margin-left: 32px }`
// contributed 0 and a shrink-to-fit parent collapsed to its own padding; the
// sibling inline content then wrapped onto a second line.  That is exactly
// baidu.com's header: #u1 sized to 52px instead of 185px and its "登录" pill
// dropped to a second row.
TEST(LayoutTest, InlineBlockWidthAndMarginWidenTheShrinkToFitParent)
{
  Page page = Build("<html><body>"
                    "<div id=\"u\" style=\"display:inline-block\">"
                    "<a id=\"b\" style=\"display:inline-block;width:58px;height:20px;"
                    "margin-left:32px\"></a></div>"
                    "<div id=\"w\" style=\"display:inline-block\">"
                    "<a id=\"c\" style=\"display:inline-block;width:58px;height:20px\"></a>"
                    "</div></body></html>");
  const auto inline_block = [&](std::string_view selector) -> const LayoutBox* {
    dom::Element* element = dom::QuerySelector(*page.doc, selector);
    if (element == nullptr) {
      return nullptr;
    }
    const InlineBox* holder = nullptr;
    return FindInlineBlock(*page.root, element, holder);
  };
  const LayoutBox* u = inline_block("#u");
  ASSERT_NE(u, nullptr);
  EXPECT_FLOAT_EQ(u->width, 90.0f); // 58 + margin-left 32

  const LayoutBox* w = inline_block("#w");
  ASSERT_NE(w, nullptr);
  EXPECT_FLOAT_EQ(w->width, 58.0f); // the width alone, no margin

  // The child keeps its place on the parent's only line, offset by its margin.
  const LayoutBox* b = inline_block("#b");
  ASSERT_NE(b, nullptr);
  EXPECT_FLOAT_EQ(b->x - u->content_x(), 32.0f);
  EXPECT_FLOAT_EQ(b->y - u->content_y(), 0.0f); // not pushed to a second line
}

// A specified width on a block-level child also bounds the parent's max-content
// contribution (the child's own content may be empty).
TEST(LayoutTest, BlockChildSpecifiedWidthWidensTheShrinkToFitParent)
{
  Page page = Build("<html><body>"
                    "<div id=\"u\" style=\"display:inline-block\">"
                    "<div id=\"b\" style=\"width:120px;margin-right:10px\"></div>"
                    "</div></body></html>");
  dom::Element* u_element = dom::QuerySelector(*page.doc, "#u");
  ASSERT_NE(u_element, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* u = FindInlineBlock(*page.root, u_element, holder);
  ASSERT_NE(u, nullptr);
  EXPECT_FLOAT_EQ(u->width, 130.0f);
}

TEST(LayoutTest, NestedInlineSplitsAroundInFlowBlocksInSourceOrder)
{
  Page page = Build("<body style='margin:0'><span style='font-size:12px'>before"
                    "<em><div id=first style='height:32px'>row</div>"
                    "<div id=hidden style='display:none'>hidden</div>"
                    "<p id=second style='margin:0;height:20px'>details</p></em>"
                    "after</span></body>");
  const auto* body = FindBox(*page.root, "body", *page.doc);
  const auto* first = FindBox(*page.root, "#first", *page.doc);
  const auto* second = FindBox(*page.root, "#second", *page.doc);
  ASSERT_NE(body, nullptr);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(FindBox(*page.root, "#hidden", *page.doc), nullptr);
  ASSERT_EQ(body->lines.size(), 2u);
  ASSERT_EQ(body->lines[0].runs.size(), 1u);
  ASSERT_EQ(body->lines[1].runs.size(), 1u);
  EXPECT_EQ(body->lines[0].runs[0].text, "before");
  EXPECT_EQ(body->lines[1].runs[0].text, "after");
  EXPECT_FLOAT_EQ(body->lines[1].runs[0].font_size, 12);
  EXPECT_LT(body->lines[0].runs[0].y, first->y);
  EXPECT_FLOAT_EQ(first->y + first->height, second->y);
  EXPECT_GE(body->lines[1].runs[0].y, second->y + second->height);
}

TEST(LayoutTest, InlineBlockHoldsBlockChildren)
{
  // The inline-block's content is a block formatting context; a block child
  // stacks vertically inside it (an outer <div> is used: a <p> would be
  // auto-closed by a nested <div>).
  auto doc = html::Parser("<body><div>L<span style=\"display:inline-block;width:120px\">"
                          "<div>one</div><div>two</div></span>R</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  dom::Element* el = dom::QuerySelector(*doc, "span");
  ASSERT_NE(el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* block = FindInlineBlock(*root, el, holder);
  ASSERT_NE(block, nullptr);
  ASSERT_EQ(block->children.size(), 2u);
  EXPECT_GT(block->children[1]->y, block->children[0]->y); // stacks vertically
  EXPECT_LE(block->children[0]->width, 120.0f + 0.01f);
}

TEST(LayoutTest, InlineBlockNestedInsideInlineElement)
{
  auto doc =
      html::Parser("<body><p><span>a<span style=\"display:inline-block;width:40px;height:20px\">x"
                   "</span>b</span></p></body>")
          .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* p = FindBox(*root, "p", *doc);
  ASSERT_NE(p, nullptr);
  ASSERT_EQ(p->lines[0].boxes.size(), 1u);
  const InlineBox& ib = p->lines[0].boxes[0];
  ASSERT_NE(ib.block_box, nullptr);
  EXPECT_FLOAT_EQ(ib.width, 40.0f);
  EXPECT_FLOAT_EQ(ib.height, 20.0f);
}

TEST(LayoutTest, InlineBlockBorderBoxSitsAtMarginEdge)
{
  // Regression: the inner block's border-box origin is at the margin edge
  // (not shifted by -(border+padding), which pushed the left/top borders
  // off-canvas).
  auto doc = html::Parser("<body><div><span style=\"display:inline-block;border:3px solid #003366;"
                          "padding:10px\">x</span></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 400);
  dom::Element* el = dom::QuerySelector(*doc, "span");
  ASSERT_NE(el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* block = FindInlineBlock(*root, el, holder);
  ASSERT_NE(block, nullptr);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  EXPECT_GE(block->x, div->content_x() - 0.01f); // left border on screen
  EXPECT_FLOAT_EQ(block->border_left, 3.0f);
  EXPECT_FLOAT_EQ(block->padding_left, 10.0f);
}

TEST(LayoutTest, InlineBlockExplicitHeightNotGrownByContent)
{
  // CSS2.2 10.6.2: a specified height wins; content taller overflows rather
  // than growing the box.
  auto doc = html::Parser("<body><div><span style=\"display:inline-block;width:60px;height:20px\">"
                          "tail<br>content</span></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 400);
  dom::Element* el = dom::QuerySelector(*doc, "span");
  ASSERT_NE(el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* block = FindInlineBlock(*root, el, holder);
  ASSERT_NE(block, nullptr);
  EXPECT_FLOAT_EQ(block->height, 20.0f);
}

TEST(LayoutTest, VerticalAlignEqualHeightBoxesFlatten)
{
  // Three inline-blocks of the same height (60px) with top/middle/bottom
  // vertical-align fill the same 60px line box: they all overlap (flatten) at
  // the same y instead of stacking their heights.
  auto doc = html::Parser("<body><div>"
                          "<span style=\"display:inline-block;width:40px;height:60px;"
                          "vertical-align:top\">t</span>"
                          "<span style=\"display:inline-block;width:40px;height:60px;"
                          "vertical-align:middle\">m</span>"
                          "<span style=\"display:inline-block;width:40px;height:60px;"
                          "vertical-align:bottom\">b</span>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->lines.size(), 1u);
  const Line& line = div->lines[0];
  ASSERT_EQ(line.boxes.size(), 3u);
  EXPECT_FLOAT_EQ(line.height, 60.0f);
  // All three boxes flatten to the same top y.
  EXPECT_FLOAT_EQ(line.boxes[0].y, line.boxes[1].y);
  EXPECT_FLOAT_EQ(line.boxes[1].y, line.boxes[2].y);
}

TEST(LayoutTest, WrappedInlineBlockRowsKeepLeadingGap)
{
  // Regression: baseline-aligned inline-blocks of height ~line-height must
  // still leave the strut's leading gap between wrapped rows, instead of the
  // rows touching (Y += box height with no leading).
  auto doc = html::Parser("<body><div style=\"width:200px\">"
                          "<span style=\"display:inline-block;width:110px;height:20px\">w110</span>"
                          "<span style=\"display:inline-block;width:110px;height:20px\">w110</span>"
                          "<span style=\"display:inline-block;width:110px;height:20px\">w110</span>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  // Three 110px boxes in a 200px container wrap onto three separate lines.
  ASSERT_EQ(div->lines.size(), 3u);
  const float gap01 = div->lines[1].boxes[0].y - div->lines[0].boxes[0].y;
  const float gap12 = div->lines[2].boxes[0].y - div->lines[1].boxes[0].y;
  // Each row is taller than its 20px box: the leading leaves a gap between
  // consecutive rows.
  EXPECT_GT(gap01, 20.0f);
  EXPECT_GT(gap12, 20.0f);
  EXPECT_LT(gap01, 20.0f + 4.0f); // a small (~1-2px) leading, not a whole box
  EXPECT_LT(gap12, 20.0f + 4.0f);
}

TEST(LayoutTest, FloatLeftHugsContainingBlockLeftEdge)
{
  // A float:left box is out of flow, placed at the block's left edge with its
  // specified size.
  auto doc = html::Parser("<body><div style=\"width:400px\">"
                          "<span style=\"float:left;width:100px;height:60px\">L</span>"
                          "text</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const LayoutBox* f = div->floats[0].get();
  EXPECT_FLOAT_EQ(f->x, div->content_x()); // hugs the left edge
  EXPECT_FLOAT_EQ(f->width, 100.0f);
  EXPECT_FLOAT_EQ(f->height, 60.0f);
}

// CSS 2.2 §10.4: a float's used width is clamped by max-width.  Ignoring the
// clamp left baidu.com's `float:left; width:369px; max-width:calc(50% - 9px)`
// items at 369px, so they could not share a row and the two-column hot-search
// list rendered as one column.
TEST(LayoutTest, FloatWidthHonorsMaxWidth)
{
  auto doc = html::Parser("<body><div style=\"width:704px\">"
                          "<span style=\"float:left;width:369px;max-width:340px;"
                          "height:20px\"></span>"
                          "<span style=\"float:left;width:369px;"
                          "max-width:calc(50% - 9px);height:20px\"></span>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 2u);
  EXPECT_FLOAT_EQ(div->floats[0]->width, 340.0f);
  EXPECT_NEAR(div->floats[1]->width, 343.0f, 1.0f); // 50% of 704 minus 9
  EXPECT_FLOAT_EQ(div->floats[0]->y, div->floats[1]->y) << "both fit on one row";
}

// Two left floats sit side by side when they fit in the containing block.
TEST(LayoutTest, ConsecutiveLeftFloatsPlaceBeside)
{
  auto doc = html::Parser("<body><div style=\"width:400px\">"
                          "<span style=\"float:left;width:100px;height:30px\">1</span>"
                          "<span style=\"float:left;width:100px;height:30px\">2</span>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 2u);
  const LayoutBox* f1 = div->floats[0].get();
  const LayoutBox* f2 = div->floats[1].get();
  // Same band: side by side at the top.
  EXPECT_FLOAT_EQ(f2->y, f1->y);
  EXPECT_FLOAT_EQ(f2->x, f1->x + f1->width);
}

// Three floats of 150px each in a 400px container: the third wraps below.
TEST(LayoutTest, LeftFloatDropsBelowWhenBandIsFull)
{
  auto doc = html::Parser("<body><div style=\"width:400px\">"
                          "<span style=\"float:left;width:150px;height:30px\">a</span>"
                          "<span style=\"float:left;width:150px;height:30px\">b</span>"
                          "<span style=\"float:left;width:150px;height:30px\">c</span>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 3u);
  const LayoutBox* f1 = div->floats[0].get();
  const LayoutBox* f2 = div->floats[1].get();
  const LayoutBox* f3 = div->floats[2].get();
  // Two fit side by side (300 <= 400).
  EXPECT_FLOAT_EQ(f2->x, f1->x + f1->width);
  // The third (450 total) cannot: it starts at the left edge BELOW the band.
  EXPECT_GT(f3->y, f1->y + f1->height - 0.5f);
  EXPECT_FLOAT_EQ(f3->x, div->content_x());
}

// clear:both pushes a floated item below all earlier floats even when space
// remains beside them (the baidu hot-search list pattern).
TEST(LayoutTest, ClearBothPushesFloatBelowEarlierFloats)
{
  auto doc = html::Parser("<body><div style=\"width:600px\">"
                          "<span style=\"float:left;width:100px;height:36px\">1</span>"
                          "<span style=\"float:left;width:100px;height:36px;clear:both\">2</span>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 2u);
  const LayoutBox* f1 = div->floats[0].get();
  const LayoutBox* f2 = div->floats[1].get();
  // Room exists beside (200 <= 600), but clear:both forces the second float
  // to start below the first one's bottom edge.
  EXPECT_GE(f2->y, f1->y + f1->height);
  EXPECT_FLOAT_EQ(f2->x, div->content_x());
}

// A block-level box with clear:both moves below earlier floats instead of
// sliding up behind them.
TEST(LayoutTest, ClearBothMovesBlockBelowFloats)
{
  auto doc = html::Parser("<body><div style=\"width:500px\">"
                          "<span style=\"float:left;width:120px;height:40px\">F</span>"
                          "<p style=\"clear:both;margin:0\">after</p>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const LayoutBox* float_box = div->floats[0].get();
  const LayoutBox* p = FindBox(*root, "p", *doc);
  ASSERT_NE(p, nullptr);
  // The paragraph's border-box top sits at or below the float's bottom edge.
  EXPECT_GE(p->y, float_box->y + float_box->height - 0.5f);
}

TEST(LayoutTest, FloatRightHugsContainingBlockRightEdge)
{
  auto doc = html::Parser("<body><div style=\"width:400px\">"
                          "<span style=\"float:right;width:80px;height:50px\">R</span>"
                          "text</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const LayoutBox* f = div->floats[0].get();
  // Right edge of the float aligns with the containing block's content right.
  EXPECT_FLOAT_EQ(f->x + f->width, div->content_x() + div->content_width());
  EXPECT_FLOAT_EQ(f->width, 80.0f);
}

TEST(LayoutTest, FloatLeftWithPaddingStaysAtContentEdge)
{
  // A float:left with padding must sit its margin box at the containing
  // block's content left edge; its border box (and thus padding) extends
  // rightward from there and must not shift left out of the block.
  auto doc = html::Parser("<body><div style=\"width:400px\">"
                          "<span style=\"float:left;width:100px;height:50px;padding:10px\">L</span>"
                          "text</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const LayoutBox* f = div->floats[0].get();
  // Border box origin at the content left edge (margin box == border box
  // when no margin): the box must not be shifted left by its padding.
  EXPECT_FLOAT_EQ(f->x, div->content_x());
  // Width includes the padding: 100 content + 10 + 10.
  EXPECT_FLOAT_EQ(f->width, 120.0f);
}

TEST(LayoutTest, FloatRightWithMarginKeepsRightEdge)
{
  // A float:right with a left margin must still align its right margin box
  // with the containing block's content right edge; the margin is taken out
  // of the space between, not by shifting the whole box left.
  auto doc =
      html::Parser("<body><div style=\"width:400px\">"
                   "<span style=\"float:right;width:80px;height:50px;margin-left:20px\">R</span>"
                   "text</div></body>")
          .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const LayoutBox* f = div->floats[0].get();
  // Right edge of the float (border box) aligns with the containing block's
  // content right edge.  The left margin sits between the float and the
  // content to its left; it does not shift the float off the right edge.
  EXPECT_FLOAT_EQ(f->x + f->width, div->content_x() + div->content_width());
}

TEST(LayoutTest, FloatInsideTranslatedInlineBlockKeepsPosition)
{
  // A float inside an inline-block is laid out at a local origin and then the
  // whole inline-block (including its floats) is translated to its final
  // position.  The float must move with its container.
  auto doc = html::Parser("<body><div style=\"width:400px;padding-top:100px\">"
                          "<span style=\"display:inline-block\">"
                          "<span style=\"float:left;width:50px;height:30px\">L</span>"
                          "</span></div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);

  // Find the inline-block span and the div.
  dom::Element* inline_span = dom::QuerySelector(*doc, "body div span");
  ASSERT_NE(inline_span, nullptr);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* ib = FindInlineBlock(*root, inline_span, holder);
  ASSERT_NE(ib, nullptr);
  ASSERT_EQ(ib->floats.size(), 1u);
  const LayoutBox* f = ib->floats[0].get();

  // The float's absolute position = inline-block's translated position + the
  // float's offset within it (the float hugs the inline-block's left edge).
  EXPECT_FLOAT_EQ(f->x, ib->x);
  // y must reflect the outer padding-top translation, not a local origin.
  EXPECT_FLOAT_EQ(f->y, ib->y);
}

TEST(LayoutTest, FloatShiftsFollowingLineStart)
{
  // A left float pushes the line box right so the text wraps around it.
  auto doc = html::Parser("<body><div style=\"width:400px\">"
                          "<span style=\"float:left;width:100px;height:60px\">L</span>"
                          "aaabbb cccddd eeefff</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const LayoutBox* f = div->floats[0].get();
  ASSERT_FALSE(div->lines.empty());
  // The first line's first run starts to the right of the left float's edge.
  const float float_right = f->x + f->width;
  EXPECT_GE(div->lines[0].runs[0].x, float_right - 0.01f);
}

TEST(LayoutTest, CjkTextWrapsInsideFloatHeight)
{
  // CJK text may break anywhere, so a long run keeps wrapping on indented
  // lines (still inside the left float's height) rather than jumping back to
  // the left edge or overlapping the float.
  auto doc = html::Parser("<body><div style=\"width:300px\">"
                          "<span style=\"float:left;width:100px;height:80px\">L</span>"
                          "\xE5\x8F\xB3\xE4\xBE\xA7\xE6\x96\x87\xE5\xAD\x97"
                          "\xE5\x8F\xB3\xE4\xBE\xA7\xE6\x96\x87\xE5\xAD\x97"
                          "\xE5\x8F\xB3\xE4\xBE\xA7\xE6\x96\x87\xE5\xAD\x97"
                          "\xE5\x8F\xB3\xE4\xBE\xA7\xE6\x96\x87\xE5\xAD\x97"
                          "\xE5\x8F\xB3\xE4\xBE\xA7\xE6\x96\x87\xE5\xAD\x97"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const float float_bottom = div->floats[0]->y + div->floats[0]->height;
  const float float_right = div->floats[0]->x + div->floats[0]->width;
  ASSERT_GE(div->lines.size(), 2u);
  // Lines whose Y extent still overlaps the float stay indented to its right;
  // the first line does, and so does a later line still inside its height.
  for (const Line& l : div->lines) {
    for (const TextRun& r : l.runs) {
      if (r.y < float_bottom) {
        EXPECT_GE(r.x, float_right - 0.01f) << "run inside float height must indent";
      }
    }
  }
}

TEST(LayoutTest, FullwidthPunctuationBreaksCjkLines)
{
  // A paragraph that starts with a fullwidth comma (U+FF0C) — which used to be
  // treated as a non-CJK character — was measured as one unbreakable word and
  // overflowed its narrow container.  Fullwidth punctuation must break like
  // CJK so the text wraps inside the container.
  Page page = Build("<body><div style=\"width:120px\">"
                    "\xEF\xBC\x8C"                                     // ，fullwidth comma
                    "\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE5\xAD\x97" // 中文文字
                    "\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE5\xAD\x97" // 中文文字
                    "\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE5\xAD\x97" // 中文文字
                    "\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE5\xAD\x97" // 中文文字
                    "\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE5\xAD\x97" // 中文文字
                    "</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  ASSERT_GT(div->lines.size(), 1u);
  const float right_edge = div->x + div->width;
  for (const Line& line : div->lines) {
    for (const TextRun& run : line.runs) {
      EXPECT_LE(run.x + run.width, right_edge + 0.01f) << "CJK run must not overflow its container";
    }
  }
}

TEST(LayoutTest, BlockChildTextAvoidsParentFloat)
{
  // A float belongs to the enclosing block formatting context: the text of a
  // block-level child (e.g. <h3>) that vertically overlaps the float must
  // indent past it, not render underneath it.
  auto doc = html::Parser("<body><div style=\"width:500px\">"
                          "<span style=\"float:left;width:120px;height:80px\">L</span>"
                          "<h3>\xE6\xA0\x87\xE9\xA2\x98\xE6\x96\x87\xE6\x9C\xAC</h3>"
                          "</div></body>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800);
  const LayoutBox* div = FindBox(*root, "div", *doc);
  ASSERT_NE(div, nullptr);
  ASSERT_EQ(div->floats.size(), 1u);
  const float float_right = div->floats[0]->x + div->floats[0]->width;
  const float float_bottom = div->floats[0]->y + div->floats[0]->height;
  const LayoutBox* h3 = FindBox(*root, "h3", *doc);
  ASSERT_NE(h3, nullptr);
  ASSERT_FALSE(h3->lines.empty());
  // The h3 text overlaps the float vertically and must start to its right.
  for (const Line& l : h3->lines) {
    for (const TextRun& r : l.runs) {
      if (r.y < float_bottom) {
        EXPECT_GE(r.x, float_right - 0.01f);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Flex layout (monospace fallback: each character is font_size px wide)
// ---------------------------------------------------------------------------

TEST(FlexLayoutTest, ItemsFlowInRow)
{
  Page page = Build("<body><div style=\"display:flex\"><div>a</div><div>b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  const LayoutBox* a = flex->children[0].get();
  const LayoutBox* b = flex->children[1].get();
  EXPECT_FLOAT_EQ(a->width, 16.0f); // "a" at 16px
  EXPECT_FLOAT_EQ(b->width, 16.0f);
  EXPECT_FLOAT_EQ(a->x, 8.0f); // container content starts at body content x
  EXPECT_FLOAT_EQ(b->x, 24.0f);
  EXPECT_FLOAT_EQ(a->y, b->y);
}

TEST(FlexLayoutTest, FlexGrowDistributesFreeSpace)
{
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div style=\"flex-grow:1\">a</div>"
                    "<div style=\"flex-grow:2\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  const LayoutBox* a = flex->children[0].get();
  const LayoutBox* b = flex->children[1].get();
  // Container content width 784; items 16 each; free 752 split 1:2.
  EXPECT_NEAR(a->width, 16.0f + 752.0f / 3.0f, 0.01f);
  EXPECT_NEAR(b->width, 16.0f + 752.0f * 2.0f / 3.0f, 0.01f);
  EXPECT_NEAR(b->x, 8.0f + a->width, 0.01f);
}

TEST(FlexLayoutTest, FlexShrinkReducesOverflow)
{
  Page page = Build("<body><div style=\"display:flex; width:100px\">"
                    "<div style=\"width:80px\">a</div>"
                    "<div style=\"width:80px\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  const LayoutBox* a = flex->children[0].get();
  const LayoutBox* b = flex->children[1].get();
  // Container 100, outer sum 160, free -60, equal shrink weights -> 50 each.
  EXPECT_NEAR(a->width, 50.0f, 0.01f);
  EXPECT_NEAR(b->width, 50.0f, 0.01f);
}

TEST(FlexLayoutTest, FlexBasisSizesItem)
{
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div style=\"flex-basis:100px\">a</div>"
                    "<div style=\"flex-basis:50px\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  EXPECT_FLOAT_EQ(flex->children[0]->width, 100.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->width, 50.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->x, 108.0f);
}

TEST(FlexLayoutTest, FlexShorthand)
{
  // flex:1 == grow 1, shrink 1, basis 0: items share the width equally.
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div style=\"flex:1\">a</div>"
                    "<div style=\"flex:1\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  EXPECT_NEAR(flex->children[0]->width, 392.0f, 0.01f);
  EXPECT_NEAR(flex->children[1]->width, 392.0f, 0.01f);
}

TEST(FlexLayoutTest, JustifyContentCenter)
{
  Page page =
      Build("<body><div style=\"display:flex; justify-content:center\"><div>a</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 1u);
  EXPECT_FLOAT_EQ(flex->children[0]->x, 8.0f + (784.0f - 16.0f) / 2.0f);
}

TEST(FlexLayoutTest, JustifyContentFlexEnd)
{
  Page page = Build(
      "<body><div style=\"display:flex; justify-content:flex-end\"><div>a</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 1u);
  EXPECT_FLOAT_EQ(flex->children[0]->x, 8.0f + 784.0f - 16.0f);
}

TEST(FlexLayoutTest, JustifyContentSpaceBetween)
{
  Page page = Build("<body><div style=\"display:flex; justify-content:space-between\">"
                    "<div>a</div><div>b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  EXPECT_FLOAT_EQ(flex->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->x, 8.0f + 784.0f - 16.0f);
}

TEST(FlexLayoutTest, ColumnStacksVertically)
{
  Page page = Build("<body><div style=\"display:flex; flex-direction:column\">"
                    "<div>a</div><div>b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  const LayoutBox* a = flex->children[0].get();
  const LayoutBox* b = flex->children[1].get();
  EXPECT_FLOAT_EQ(a->x, b->x);
  EXPECT_FLOAT_EQ(a->y, 8.0f);
  EXPECT_FLOAT_EQ(b->y, 8.0f + a->height);
}

TEST(FlexLayoutTest, AlignItemsCenter)
{
  Page page = Build("<body><div style=\"display:flex; align-items:center; height:100px\">"
                    "<div style=\"height:20px\">a</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 1u);
  // Single line stretches to the container height; the item is centered.
  EXPECT_FLOAT_EQ(flex->children[0]->y, 8.0f + (100.0f - 20.0f) / 2.0f);
}

TEST(FlexLayoutTest, SingleLineCrossAlignmentUsesConstrainedHeight)
{
  Page page = Build(R"HTML(
    <style>
      .row { display:flex; min-height:300px; align-items:center }
      #mixed { height:100%; min-height:200px }
    </style>
    <div class="row"><div id="short" style="height:60px"></div></div>
    <div class="row" id="mixed"><div id="tall" style="height:250px"></div></div>
    <div class="row" id="last" style="height:120px"><div id="min" style="height:40px"></div></div>
  )HTML");
  const auto check = [&](std::string_view parent, std::string_view selector, float offset) {
    const auto* item = FindBox(*page.root, selector, *page.doc);
    ASSERT_NE(item, nullptr);
    const auto* row = FindBox(*page.root, parent, *page.doc);
    ASSERT_NE(row, nullptr);
    EXPECT_FLOAT_EQ(item->y - row->content_y(), offset);
  };
  check(".row", "#short", 120);
  check("#mixed", "#tall", 0);
  check("#last", "#min", 130);
}

TEST(FlexLayoutTest, StretchedColumnLaysOutItsChildrenAtTheUsedHeight)
{
  Page page = Build(R"HTML(
    <div style="display:flex;height:320px">
      <div id="rail" style="display:flex;flex-direction:column;padding:10px">
        <div style="height:60px"></div>
        <div id="fill" style="flex:1"></div>
        <div id="end" style="height:20px"></div>
      </div>
    </div>)HTML");
  const auto* rail = FindBox(*page.root, "#rail", *page.doc);
  const auto* fill = FindBox(*page.root, "#fill", *page.doc);
  const auto* end = FindBox(*page.root, "#end", *page.doc);
  ASSERT_NE(rail, nullptr);
  ASSERT_NE(fill, nullptr);
  ASSERT_NE(end, nullptr);
  EXPECT_FLOAT_EQ(fill->height, 220);
  EXPECT_FLOAT_EQ(end->y + end->height, rail->content_y() + rail->content_height());
}

TEST(FlexLayoutTest, AlignItemsStretchDefault)
{
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div style=\"height:50px\">a</div><div>b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  EXPECT_FLOAT_EQ(flex->children[0]->height, 50.0f);
  // The auto-height item stretches to the line's cross size.
  EXPECT_FLOAT_EQ(flex->children[1]->height, 50.0f);
}

TEST(FlexLayoutTest, FlexWrapCreatesLines)
{
  Page page = Build("<body><div style=\"display:flex; flex-wrap:wrap; width:100px\">"
                    "<div style=\"width:60px\">a</div>"
                    "<div style=\"width:30px\">b</div>"
                    "<div style=\"width:60px\">c</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 3u);
  const LayoutBox* a = flex->children[0].get();
  const LayoutBox* b = flex->children[1].get();
  const LayoutBox* c = flex->children[2].get();
  // Line 1 = [a, b] (60 + 30 = 90 <= 100); line 2 = [c].
  EXPECT_FLOAT_EQ(a->x, 8.0f);
  EXPECT_FLOAT_EQ(b->x, 8.0f + 60.0f);
  EXPECT_FLOAT_EQ(c->x, 8.0f);
  EXPECT_FLOAT_EQ(a->y, 8.0f);
  EXPECT_FLOAT_EQ(c->y, 8.0f + a->height);
}

TEST(FlexLayoutTest, GapSpacesItems)
{
  Page page = Build("<body><div style=\"display:flex; gap:10px\">"
                    "<div>a</div><div>b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  EXPECT_FLOAT_EQ(flex->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->x, 8.0f + 16.0f + 10.0f);
}

TEST(FlexLayoutTest, RowReverseMirrorsItems)
{
  Page page = Build("<body><div style=\"display:flex; flex-direction:row-reverse\">"
                    "<div>a</div><div>b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  // "a" is the first item but appears at the right (main-end) edge.
  EXPECT_FLOAT_EQ(flex->children[0]->x, 8.0f + 784.0f - 16.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->x, 8.0f + 784.0f - 32.0f);
}

TEST(FlexLayoutTest, OverflowWithJustifyFlexEndPacksAtStart)
{
  // Regression: with negative free space (items do not shrink), every
  // justify-content value must pack toward main-start (CSS Flexbox 1 §8.2).
  // Previously flex-end set a negative cursor, pushing items off the left
  // edge of the container.
  Page page = Build("<body><div style=\"display:flex; width:100px; justify-content:flex-end\">"
                    "<div style=\"width:80px; flex-shrink:0\">a</div>"
                    "<div style=\"width:80px; flex-shrink:0\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  const LayoutBox* a = flex->children[0].get();
  const LayoutBox* b = flex->children[1].get();
  // Packed from the start; the overflow runs off the right edge.
  EXPECT_FLOAT_EQ(a->x, 8.0f);
  EXPECT_FLOAT_EQ(b->x, 8.0f + 80.0f);
}

TEST(FlexLayoutTest, ShrinkWeightUsesContentBoxBase)
{
  // Regression: the scaled flex shrink factor uses the content-box flex base
  // size (CSS Flexbox 1 §9.7), not border+padding+content.  Two items with
  // equal content (60px) but different borders must shrink to equal content
  // widths even though their outer sizes differ.
  Page page = Build("<body><div style=\"display:flex; width:100px\">"
                    "<div style=\"width:60px; border:10px solid\">a</div>"
                    "<div style=\"width:60px\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  const LayoutBox* a = flex->children[0].get();
  const LayoutBox* b = flex->children[1].get();
  // Outer sizes: a = 60+20 = 80, b = 60.  Total 140, container 100, free -40.
  // Equal content-box weights (60/60) split the reduction 20/20.
  EXPECT_NEAR(a->content_width(), 40.0f, 0.01f);
  EXPECT_NEAR(b->content_width(), 40.0f, 0.01f);
  // Both outer boxes fit the 100px container exactly.
  EXPECT_NEAR(a->width + b->width, 100.0f, 0.01f);
}

TEST(FlexLayoutTest, OrderReordersItems)
{
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div id=\"a\" style=\"order:2\">a</div>"
                    "<div id=\"b\" style=\"order:1\">b</div>"
                    "<div id=\"c\" style=\"order:1\">c</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 3u);
  // Ascending order; equal order keeps document order (b before c).
  EXPECT_EQ(flex->children[0]->element->Id().value(), "b");
  EXPECT_EQ(flex->children[1]->element->Id().value(), "c");
  EXPECT_EQ(flex->children[2]->element->Id().value(), "a");
  EXPECT_FLOAT_EQ(flex->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->x, 24.0f);
  EXPECT_FLOAT_EQ(flex->children[2]->x, 40.0f);
}

TEST(FlexLayoutTest, AlignSelfOverridesAlignItems)
{
  Page page = Build("<body><div style=\"display:flex; align-items:center; height:100px\">"
                    "<div style=\"height:20px\">a</div>"
                    "<div style=\"height:20px; align-self:flex-start\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  // Default align-items centers both, but align-self:flex-start pins b to the
  // cross-start (top) edge.
  EXPECT_FLOAT_EQ(flex->children[0]->y, 8.0f + (100.0f - 20.0f) / 2.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->y, 8.0f);
}

TEST(FlexLayoutTest, AlignSelfStretchOverridePreventsStretch)
{
  // align-self:flex-start also disables the default stretch for an
  // auto-height item.
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div style=\"height:50px\">a</div>"
                    "<div style=\"align-self:flex-start\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  EXPECT_FLOAT_EQ(flex->children[0]->height, 50.0f);
  // b is not stretched: its height stays at the line-height content box.
  EXPECT_LT(flex->children[1]->height, 50.0f);
}

TEST(FlexLayoutTest, MinWidthClampsShrink)
{
  Page page = Build("<body><div style=\"display:flex; width:100px\">"
                    "<div style=\"width:80px; min-width:60px\">a</div>"
                    "<div style=\"width:80px\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  // Equal shrink (both base 80) would give 50/50, but a's min-width floors it
  // at 60; b takes the remaining reduction.
  EXPECT_NEAR(flex->children[0]->width, 60.0f, 0.01f);
  EXPECT_NEAR(flex->children[1]->width, 50.0f, 0.01f);
}

TEST(FlexLayoutTest, MaxWidthClampsGrow)
{
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div style=\"width:16px; max-width:20px; flex-grow:1\">a</div>"
                    "<div style=\"width:16px; flex-grow:1\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  // Equal growth would give both ~392, but a is capped at its 20px max-width
  // (the freed space is not re-distributed — documented limitation).
  EXPECT_NEAR(flex->children[0]->width, 20.0f, 0.01f);
  EXPECT_NEAR(flex->children[1]->width, 16.0f + 752.0f / 2.0f, 0.01f);
}

TEST(FlexLayoutTest, AutoMarginCentersOnMainAxis)
{
  // margin: auto on the main axis absorbs the free space, centering the item
  // (CSS Flexbox 1 §8.1); it overrides justify-content.
  Page page = Build("<body><div style=\"display:flex\">"
                    "<div style=\"margin:0 auto\">a</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 1u);
  // (784 - 16) / 2 = 384 on each side.
  EXPECT_NEAR(flex->children[0]->x, 8.0f + 384.0f, 0.01f);
}

TEST(FlexLayoutTest, AutoMarginOnCrossAxis)
{
  Page page = Build("<body><div style=\"display:flex; height:100px\">"
                    "<div style=\"margin-top:auto; margin-bottom:auto; height:20px\">a</div>"
                    "</div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 1u);
  // (100 - 20) / 2 = 40 pushed down by the auto top margin.
  EXPECT_NEAR(flex->children[0]->y, 8.0f + 40.0f, 0.01f);
}

TEST(FlexLayoutTest, ColumnMinHeightClamps)
{
  Page page = Build("<body><div style=\"display:flex; flex-direction:column; height:100px\">"
                    "<div style=\"height:80px; min-height:60px\">a</div>"
                    "<div style=\"height:80px\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  // Column main axis is height: equal shrink would give 50/50, but a's
  // min-height floors it at 60.
  EXPECT_NEAR(flex->children[0]->height, 60.0f, 0.01f);
  EXPECT_NEAR(flex->children[1]->height, 50.0f, 0.01f);
}

TEST(FlexLayoutTest, AlignSelfOnColumnCrossAxis)
{
  // In a column, align-self acts on the horizontal (cross) axis.
  Page page = Build("<body><div style=\"display:flex; flex-direction:column; "
                    "align-items:flex-start; width:200px\">"
                    "<div style=\"width:60px\">a</div>"
                    "<div style=\"width:60px; align-self:flex-end\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  // a at the cross-start (left); b pinned to the cross-end (right edge).
  EXPECT_FLOAT_EQ(flex->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(flex->children[1]->x, 8.0f + 200.0f - 60.0f);
}

TEST(FlexLayoutTest, PercentHeightContainerDoesNotCollapse)
{
  // A column flex container with height:50% is indefinite (the engine does
  // not resolve the parent height), so it must size to content rather than
  // collapsing to a definite 0.
  Page page = Build("<body><div style=\"display:flex;flex-direction:column;height:50%\">"
                    "<div style=\"height:30px\">a</div>"
                    "<div style=\"height:40px\">b</div></div></body>");
  const LayoutBox* flex = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(flex, nullptr);
  ASSERT_EQ(flex->children.size(), 2u);
  // Container height follows content (30 + 40 = 70), not 0.
  EXPECT_GT(flex->height, 0.0f);
  EXPECT_FLOAT_EQ(flex->height, 70.0f);
}

// Grid layout (monospace fallback: each character is font_size px wide)
// ---------------------------------------------------------------------------

TEST(GridLayoutTest, FrColumnsShareContainerWidth)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:1fr 1fr\">"
                    "<div>a</div><div>b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // Container content width 784 split equally between the two 1fr columns.
  EXPECT_NEAR(grid->children[0]->x, 8.0f, 0.01f);
  EXPECT_NEAR(grid->children[0]->width, 392.0f, 0.01f);
  EXPECT_NEAR(grid->children[1]->x, 8.0f + 392.0f, 0.01f);
  EXPECT_NEAR(grid->children[1]->width, 392.0f, 0.01f);
}

TEST(GridLayoutTest, FixedColumnsKeepTheirSize)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 200px\">"
                    "<div>a</div><div>b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[0]->width, 100.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f + 100.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->width, 200.0f);
}

TEST(GridLayoutTest, AutoPlacementWrapsRows)
{
  // Three items in a two-column grid: two on the first row, one on the second.
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 100px\">"
                    "<div>a</div><div>b</div><div>c</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 3u);
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[0]->y, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f + 100.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->y, 8.0f);
  // c wraps to the second row; the first row is ~line-height tall.
  EXPECT_FLOAT_EQ(grid->children[2]->x, 8.0f);
  EXPECT_NEAR(grid->children[2]->y, 8.0f + 19.2f, 0.01f);
}

TEST(GridLayoutTest, SpanAcrossColumns)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 100px 100px\">"
                    "<div style=\"grid-column: span 2\">a</div>"
                    "<div>b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // a spans columns 0-1 (200px); b flows into column 2.
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[0]->width, 200.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f + 200.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->width, 100.0f);
}

TEST(GridLayoutTest, ColumnAndRowGap)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 100px; "
                    "grid-template-rows:40px 40px; gap:10px\">"
                    "<div>a</div><div>b</div><div>c</div><div>d</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 4u);
  // b is shifted by column 1 + gap; c starts the second row + gap.
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f + 100.0f + 10.0f);
  EXPECT_FLOAT_EQ(grid->children[2]->y, 8.0f + 40.0f + 10.0f);
}

TEST(GridLayoutTest, ExplicitLinePlacement)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 100px 100px\">"
                    "<div style=\"grid-column: 2\">a</div>"
                    "<div style=\"grid-column: 3\">b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // 1-based lines: column 2 => 0-based index 1.
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f + 100.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f + 200.0f);
}

TEST(GridLayoutTest, AutoRowsSizeToContent)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px\">"
                    "<div>a</div>"
                    "<div style=\"height:50px\">b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // Row 0 (auto) sizes to item a's ~line-height; b starts below it.
  EXPECT_NEAR(grid->children[1]->y, 8.0f + 19.2f, 0.01f);
  EXPECT_FLOAT_EQ(grid->children[1]->height, 50.0f);
}

TEST(GridLayoutTest, MixedFrAndFixedColumns)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 1fr\">"
                    "<div>a</div><div>b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // The fr column takes the leftover: 784 - 100.
  EXPECT_FLOAT_EQ(grid->children[0]->width, 100.0f);
  EXPECT_NEAR(grid->children[1]->width, 684.0f, 0.01f);
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f + 100.0f);
}

TEST(GridLayoutTest, MinmaxMinimumWinsForTinyContent)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:minmax(120px, 200px)\">"
                    "<div>a</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 1u);
  // The auto-sized track clamps up to the 120px minimum.
  EXPECT_FLOAT_EQ(grid->children[0]->width, 120.0f);
}

TEST(GridLayoutTest, MinmaxMaximumClampsLongContent)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:minmax(120px, 200px)\">"
                    "<div>abcdefghijklmnopqrstuvwxyz</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 1u);
  // The 26-character word would size an auto track to 416px; the 200px max
  // clamps it.
  EXPECT_FLOAT_EQ(grid->children[0]->width, 200.0f);
}

TEST(GridLayoutTest, MinmaxMinContentBeatsMax)
{
  Page page =
      Build("<body><div style=\"display:grid; grid-template-columns:minmax(min-content, 100px)\">"
            "<div>abcdefghijklmnopqrstuvwxyz</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 1u);
  // min-content (416px) is larger than the 100px max: the minimum wins
  // (spec §5.1).
  EXPECT_FLOAT_EQ(grid->children[0]->width, 416.0f);
}

// Default align-items is stretch (CSS Grid 1 §8.3.1 / CSS Box Alignment 3):
// an item with an auto block size fills its grid area's row span.  Without it
// an empty item has zero height and paints nothing at all — the grid golden
// fixture rendered as a bare container background.  Placement is explicit:
// auto-placement does not yet skip explicitly occupied cells.
TEST(GridLayoutTest, ItemsStretchToFillRowTracks)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 100px; "
                    "grid-template-rows:50px 70px; gap:10px\">"
                    "<div style=\"grid-row: 1; grid-column: 1\"></div>"
                    "<div style=\"grid-row: 2; grid-column: 1\"></div>"
                    "<div style=\"grid-column: 2; grid-row: 1 / 3\"></div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 3u);
  EXPECT_FLOAT_EQ(grid->children[0]->height, 50.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->height, 70.0f);
  // The row span (lines 1-3) covers both tracks plus the gap between them.
  EXPECT_FLOAT_EQ(grid->children[2]->height, 50.0f + 10.0f + 70.0f);
}

// An explicit block size disables stretch; the item keeps its own height.
TEST(GridLayoutTest, StretchRespectsExplicitHeight)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px; "
                    "grid-template-rows:50px\">"
                    "<div style=\"height:20px\"></div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 1u);
  EXPECT_FLOAT_EQ(grid->children[0]->height, 20.0f);
}

// Auto block margins absorb the free space instead of stretching (CSS Box
// Alignment 3 §5.3 / the flex rule the engine already follows).
TEST(GridLayoutTest, StretchDisabledByAutoBlockMargins)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px; "
                    "grid-template-rows:50px\">"
                    "<div style=\"margin-top:auto; height:20px\"></div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 1u);
  EXPECT_FLOAT_EQ(grid->children[0]->height, 20.0f);
}

// Stretched height is the border box: margins, borders and padding are
// subtracted from the area (mirror of the flex cross stretch).
TEST(GridLayoutTest, StretchAccountsForMarginsAndBorderPadding)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px; "
                    "grid-template-rows:50px\">"
                    "<div style=\"margin:5px; border:2px solid black; padding:3px\"></div>"
                    "</div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 1u);
  EXPECT_FLOAT_EQ(grid->children[0]->height, 50.0f - 10.0f);
  EXPECT_FLOAT_EQ(grid->children[0]->content_height(), 50.0f - 10.0f - 4.0f - 6.0f);
}

TEST(GridLayoutTest, NamedLinesPlaceItems)
{
  Page page = Build("<body><div style=\"display:grid; "
                    "grid-template-columns:[left] 100px [main] 1fr [right]\">"
                    "<div style=\"grid-column:main\">a</div>"
                    "<div style=\"grid-column:right\">b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // a starts at the "main" line (after the 100px track) and fills the 1fr
  // track; b starts at "right".  The right track itself is an implicit
  // auto track sized to b's content (16px), so the fr track gets the
  // remaining 784 - 100 - 16 = 668px.
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f + 100.0f);
  EXPECT_NEAR(grid->children[0]->width, 668.0f, 0.01f);
  EXPECT_NEAR(grid->children[1]->x, 8.0f + 100.0f + 668.0f, 0.01f);
}

TEST(GridLayoutTest, NamedAreasPlaceItems)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:100px 100px; "
                    "grid-template-rows:40px 40px; grid-template-areas:'h h' 's m'\">"
                    "<div style=\"grid-area:m\">a</div>"
                    "<div style=\"grid-area:h\">b</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // b (area h) spans both columns of row 0; a (area m) sits at row 1,
  // column 2.
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->y, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->width, 200.0f);
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f + 100.0f);
  EXPECT_FLOAT_EQ(grid->children[0]->y, 8.0f + 40.0f);
}

TEST(GridLayoutTest, TemplateAreasDefineImplicitTracks)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-areas:'a b' 'a c'\">"
                    "<div style=\"grid-area:c\">x</div>"
                    "<div style=\"grid-area:a\">y</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 2u);
  // The areas create 2 implicit columns and 2 implicit rows.  Area a spans
  // both rows of column 0 (sized to y's 16px text); c sits at row 1,
  // column 2.
  EXPECT_NEAR(grid->children[1]->width, 16.0f, 0.01f); // a = column 0 only
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f + 16.0f);
  EXPECT_NEAR(grid->children[0]->y, 8.0f + 19.2f, 0.01f); // below row 0
}

TEST(GridLayoutTest, AutoFlowColumnPlacesDownColumns)
{
  Page page = Build("<body><div style=\"display:grid; grid-auto-flow:column; "
                    "grid-template-columns:100px 100px; grid-template-rows:40px 40px\">"
                    "<div>a</div><div>b</div><div>c</div><div>d</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 4u);
  // Column flow fills down each column first: a,b in column 0, c,d in
  // column 1.
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->y, 8.0f + 40.0f);
  EXPECT_FLOAT_EQ(grid->children[2]->x, 8.0f + 100.0f);
  EXPECT_FLOAT_EQ(grid->children[2]->y, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[3]->x, 8.0f + 100.0f);
  EXPECT_FLOAT_EQ(grid->children[3]->y, 8.0f + 40.0f);
}

TEST(GridLayoutTest, AutoFlowDenseBackfillsHoles)
{
  Page page = Build("<body><div style=\"display:grid; grid-auto-flow:row dense; "
                    "grid-template-columns:100px 100px 100px\">"
                    "<div style=\"grid-column: span 2\">a</div>"
                    "<div>b</div><div>c</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 3u);
  // a occupies row 0 columns 0-1; dense placement backfills b into the
  // hole at row 0 column 2, then c wraps to row 1.
  EXPECT_FLOAT_EQ(grid->children[0]->width, 200.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->x, 8.0f + 200.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->y, 8.0f);
  EXPECT_FLOAT_EQ(grid->children[2]->x, 8.0f);
  EXPECT_NEAR(grid->children[2]->y, 8.0f + 19.2f, 0.01f);
}

TEST(GridLayoutTest, NegativeLineSpansToEnd)
{
  Page page = Build("<body><div style=\"display:grid; grid-template-columns:repeat(4, 100px)\">"
                    "<div style=\"grid-column:2 / -1\">a</div></div></body>");
  const LayoutBox* grid = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(grid, nullptr);
  ASSERT_EQ(grid->children.size(), 1u);
  // Start at line 2 (index 1); end at line -1 (the last line, index 4):
  // the item spans 3 tracks = 300px.
  EXPECT_FLOAT_EQ(grid->children[0]->x, 8.0f + 100.0f);
  EXPECT_FLOAT_EQ(grid->children[0]->width, 300.0f);
}

TEST(GridLayoutTest, InlineGridRendersAsAtomicInlineBox)
{
  Page page =
      Build("<body><div>t<span style=\"display:inline-grid; grid-template-columns:50px 50px\">"
            "<i>a</i><i>b</i></span>z</div></body>");
  const LayoutBox* div = FindBox(*page.root, "div", *page.doc);
  ASSERT_NE(div, nullptr);
  dom::Element* span = dom::QuerySelector(*page.doc, "span");
  ASSERT_NE(span, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* grid = FindInlineBlock(*div, span, holder);
  ASSERT_NE(grid, nullptr);
  // The inline grid lays its children out as grid items inside the atomic
  // inline box.
  ASSERT_EQ(grid->children.size(), 2u);
  EXPECT_FLOAT_EQ(grid->children[0]->width, 50.0f);
  EXPECT_FLOAT_EQ(grid->children[1]->width, 50.0f);
}

// A table with width:auto shrink-wraps its content instead of stretching
// across the full containing block (CSS2.1 17.5.2).  This prevents its
// columns from being spread apart with large gaps.
TEST(LayoutTest, TableAutoWidthShrinkToFit)
{
  Page page = Build("<body><table><tr><td>Name</td><td>Age</td></tr>"
                    "<tr><td>Alice</td><td>30</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  // Two short columns must not be stretched to the body's content width
  // (784px); they shrink to the measured content (~Name/Alice/30 wide).
  EXPECT_LT(table->width, 200.0f);
  const LayoutBox* row = table->children[0].get();
  ASSERT_EQ(row->children.size(), 2u);
  // Columns sit tightly side by side with no oversized gap.
  EXPECT_FLOAT_EQ(row->children[1]->x, row->children[0]->x + row->children[0]->width);
  // The first column is as wide as its content (Name is the widest cell).
  EXPECT_GT(row->children[0]->width, row->children[1]->width);
}

// An explicit table width is still honored.
TEST(LayoutTest, TableExplicitWidthIsNotShrunk)
{
  Page page =
      Build("<body><table style=\"width: 400px\"><tr><td>A</td><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  EXPECT_FLOAT_EQ(table->width, 400.0f);
}

// The table's caption is laid out above the rows at the table width and its
// natural width widens the table when larger than the columns (CSS2.1 table
// model; the caption participates in the table's intrinsic width).
TEST(LayoutTest, TableCaptionLaidOutAboveRows)
{
  Page page = Build("<body><table><caption>Cap</caption>"
                    "<tr><td>A</td><td>B</td></tr></table></body>");
  const LayoutBox* table = FindBox(*page.root, "table", *page.doc);
  ASSERT_NE(table, nullptr);
  ASSERT_GE(table->children.size(), 1u);
  const LayoutBox* caption = table->children[0].get();
  ASSERT_NE(caption, nullptr);
  EXPECT_EQ(caption->element->tag_name(), "caption");
  // The caption sits above the first row and spans the table width.
  EXPECT_FLOAT_EQ(caption->y, table->y);
  EXPECT_GT(table->children[1]->y, caption->y);
  EXPECT_FLOAT_EQ(caption->width, table->width);
  // The caption widened the table to hold it (wider than the two columns
  // alone, which measure only ~32px with the monospace fallback).
  EXPECT_GT(table->width, 40.0f);
  // The caption's text is laid out inside the caption box above the rows,
  // centered over the table (UA caption { text-align: center }).
  ASSERT_GE(caption->lines.size(), 1u);
  ASSERT_GE(caption->lines[0].runs.size(), 1u);
  EXPECT_GE(caption->lines[0].runs[0].y, caption->content_y());
  // The text's center coincides with the table's center.
  const float text_center = caption->lines[0].runs[0].x + caption->lines[0].runs[0].width / 2.0f;
  EXPECT_NEAR(text_center, table->x + table->width / 2.0f, 0.01f);
}

// <li> is display:list-item and its first line carries a marker run (the
// bullet/ordinal) in the gutter left of the content.
TEST(LayoutTest, ListItemHasMarkerRun)
{
  Page page = Build("<body><ul><li>one</li><li>two</li></ul></body>");
  const LayoutBox* ul = FindBox(*page.root, "ul", *page.doc);
  ASSERT_NE(ul, nullptr);
  ASSERT_EQ(ul->children.size(), 2u);
  const LayoutBox* li = ul->children[0].get();
  EXPECT_EQ(li->style.display, style::Display::kListItem);
  // The item reserved a gutter for the marker (UA <ul> padding + marker gap).
  EXPECT_GT(li->padding_left, 0.0f);
  // The first line's first run is the marker, to the left of the content.
  ASSERT_GE(li->lines.size(), 1u);
  ASSERT_GE(li->lines[0].runs.size(), 2u);
  EXPECT_EQ(li->lines[0].runs[0].text, "\xE2\x80\xA2 ");
  EXPECT_LT(li->lines[0].runs[0].x, li->lines[0].runs[1].x);
}

// Regression: the list marker must stay on-screen.  A padded block's border
// box sits at its margin edge; its padding must not shift the border box (and
// the marker drawn just left of the content) to a negative x off-canvas.
TEST(LayoutTest, ListMarkerStaysOnScreen)
{
  Page page = Build("<body><ul><li>one</li></ul></body>");
  const LayoutBox* ul = FindBox(*page.root, "ul", *page.doc);
  ASSERT_NE(ul, nullptr);
  ASSERT_EQ(ul->children.size(), 1u);
  const LayoutBox* li = ul->children[0].get();
  ASSERT_GE(li->lines.size(), 1u);
  ASSERT_GE(li->lines[0].runs.size(), 2u);
  EXPECT_GE(li->lines[0].runs[0].x, 0.0f); // marker run is within the viewport
  EXPECT_GE(li->x, 0.0f);                  // <li> border box is within the viewport
  EXPECT_GT(ul->content_x(), ul->x);       // <ul> padding pushes content right
}

// <ol> items are numbered (decimal) in order.
TEST(LayoutTest, OrderedListItemsAreNumbered)
{
  Page page = Build("<body><ol><li>a</li><li>b</li><li>c</li></ol></body>");
  const LayoutBox* ol = FindBox(*page.root, "ol", *page.doc);
  ASSERT_NE(ol, nullptr);
  ASSERT_EQ(ol->children.size(), 3u);
  EXPECT_EQ(ol->children[0]->lines[0].runs[0].text, "1. ");
  EXPECT_EQ(ol->children[1]->lines[0].runs[0].text, "2. ");
  EXPECT_EQ(ol->children[2]->lines[0].runs[0].text, "3. ");
}

// A <dl> lays out its <dt> terms and <dd> values as blocks; the <dd> values
// are indented (UA margin-inline-start: 40px) below their <dt>.
TEST(LayoutTest, DlDtDdLayout)
{
  Page page = Build("<body><dl><dt>Term</dt><dd>Definition</dd>"
                    "<dt>P</dt><dd>Two per day</dd><dd>More</dd></dl></body>");
  const LayoutBox* dl = FindBox(*page.root, "dl", *page.doc);
  ASSERT_NE(dl, nullptr);
  // dl has vertical margins (UA margin-block: 1em).
  EXPECT_GT(dl->margin_top, 0.0f);
  EXPECT_GT(dl->margin_bottom, 0.0f);
  // dt, dd, dt, dd, dd -- five block children in source order.
  ASSERT_EQ(dl->children.size(), 5u);
  const LayoutBox* dt1 = dl->children[0].get();
  const LayoutBox* dd1 = dl->children[1].get();
  const LayoutBox* dt2 = dl->children[2].get();
  const LayoutBox* dd2 = dl->children[3].get();
  const LayoutBox* dd3 = dl->children[4].get();
  EXPECT_EQ(dt1->element->tag_name(), "dt");
  EXPECT_EQ(dd1->element->tag_name(), "dd");
  // dd is indented 40px from the dt's left edge.
  EXPECT_NEAR(dd1->x - dt1->x, 40.0f, 0.01f);
  EXPECT_NEAR(dd2->x - dt2->x, 40.0f, 0.01f);
  EXPECT_NEAR(dd3->x - dt1->x, 40.0f, 0.01f);
  // Each entry sits below the previous one.
  EXPECT_GT(dd1->y, dt1->y);
  EXPECT_GT(dt2->y, dd1->y);
  EXPECT_GT(dd2->y, dt2->y);
  EXPECT_GT(dd3->y, dd2->y);
}

// ---------------------------------------------------------------------------
// <details>/<summary> disclosure widget (WHATWG HTML §4.11.1).
// ---------------------------------------------------------------------------

// A closed <details> lays out only its disclosure control (the first
// <summary> child); the rest of its children get no box at all (so they are
// neither painted nor hit-testable -- hit-testing walks the layout tree).
TEST(LayoutTest, ClosedDetailsLaysOutOnlyTheSummary)
{
  Page page = Build("<body><details id=\"d\"><summary>Title</summary>"
                    "<p id=\"content\">Body</p></details></body>");
  const LayoutBox* details = FindBox(*page.root, "#d", *page.doc);
  ASSERT_NE(details, nullptr);
  ASSERT_EQ(details->children.size(), 1u);
  EXPECT_EQ(details->children[0]->element->tag_name(), "summary");
  EXPECT_EQ(FindBox(*page.root, "#content", *page.doc), nullptr);

  // The summary box is the disclosure control: a marker gutter is reserved and
  // the collapsed state is recorded for the paint layer.
  const LayoutBox* summary = details->children[0].get();
  EXPECT_TRUE(summary->details_summary);
  EXPECT_FALSE(summary->details_open);
  EXPECT_GE(summary->padding_left, 16.0f);
  // The closed details is exactly as tall as its summary.
  EXPECT_NEAR(details->height, summary->height, 0.01f);
}

// An open <details> lays out every child normally.
TEST(LayoutTest, OpenDetailsLaysOutAllChildren)
{
  Page page = Build("<body><details id=\"d\" open><summary>Title</summary>"
                    "<p id=\"content\">Body</p></details></body>");
  const LayoutBox* details = FindBox(*page.root, "#d", *page.doc);
  ASSERT_NE(details, nullptr);
  ASSERT_EQ(details->children.size(), 2u);
  EXPECT_EQ(details->children[0]->element->tag_name(), "summary");
  EXPECT_EQ(details->children[1]->element->tag_name(), "p");
  EXPECT_TRUE(details->children[0]->details_summary);
  EXPECT_TRUE(details->children[0]->details_open);
  const LayoutBox* content = FindBox(*page.root, "#content", *page.doc);
  ASSERT_NE(content, nullptr);
  EXPECT_GE(content->y, details->children[0]->y);
}

// Adding the `open` attribute changes the box tree on the next layout pass
// (the browser layer triggers ReapplyStyles on the attribute change).
TEST(LayoutTest, TogglingOpenAttributeChangesLayout)
{
  Page page = Build("<body><details id=\"d\"><summary>Title</summary>"
                    "<p id=\"content\">Body</p></details></body>");
  const LayoutBox* closed = FindBox(*page.root, "#d", *page.doc);
  ASSERT_NE(closed, nullptr);
  const float closed_height = closed->height;
  ASSERT_EQ(FindBox(*page.root, "#content", *page.doc), nullptr);

  dom::Element* details = dom::QuerySelector(*page.doc, "#d");
  ASSERT_NE(details, nullptr);
  details->SetAttribute("open", "");
  page.styles.ApplyStyles(*page.doc);
  LayoutEngine engine(page.styles);
  page.root = engine.BuildLayoutTree(*page.doc, 800.0f);

  const LayoutBox* opened = FindBox(*page.root, "#d", *page.doc);
  ASSERT_NE(opened, nullptr);
  EXPECT_NE(FindBox(*page.root, "#content", *page.doc), nullptr);
  EXPECT_TRUE(opened->children[0]->details_open);
  EXPECT_GT(opened->height, closed_height);

  // Removing it folds the content again.
  details->RemoveAttribute("open");
  page.styles.ApplyStyles(*page.doc);
  LayoutEngine second(page.styles);
  page.root = second.BuildLayoutTree(*page.doc, 800.0f);
  EXPECT_EQ(FindBox(*page.root, "#content", *page.doc), nullptr);
}

// With no <summary> child, a closed <details> renders nothing (§4.11.1: the
// engine has no UA-generated "Details" summary).
TEST(LayoutTest, ClosedDetailsWithoutSummaryRendersNothing)
{
  Page page = Build("<body><details id=\"d\"><p id=\"content\">Body</p></details></body>");
  const LayoutBox* details = FindBox(*page.root, "#d", *page.doc);
  ASSERT_NE(details, nullptr);
  EXPECT_TRUE(details->children.empty());
  EXPECT_EQ(FindBox(*page.root, "#content", *page.doc), nullptr);
  EXPECT_FLOAT_EQ(details->height, 0.0f);
}

// text-align: center / right shift the line's content within the available
// width (CSS Text 3 §5).  Used by the UA rule caption { text-align: center }.
TEST(LayoutTest, TextAlignCenterAndRight)
{
  Page center = Build("<body><div style=\"text-align:center\">centered</div></body>");
  const LayoutBox* cdiv = FindBox(*center.root, "div", *center.doc);
  ASSERT_NE(cdiv, nullptr);
  ASSERT_GE(cdiv->lines.size(), 1u);
  ASSERT_GE(cdiv->lines[0].runs.size(), 1u);
  const float c_text_center = cdiv->lines[0].runs[0].x + cdiv->lines[0].runs[0].width / 2.0f;
  EXPECT_NEAR(c_text_center, cdiv->content_x() + cdiv->content_width() / 2.0f, 0.01f);

  Page right = Build("<body><div style=\"text-align:right\">righty</div></body>");
  const LayoutBox* rdiv = FindBox(*right.root, "div", *right.doc);
  ASSERT_NE(rdiv, nullptr);
  ASSERT_GE(rdiv->lines.size(), 1u);
  ASSERT_GE(rdiv->lines[0].runs.size(), 1u);
  // The last run's right edge meets the content box's right edge.
  float right_edge = 0;
  for (const auto& run : rdiv->lines[0].runs) {
    right_edge = run.x + run.width;
  }
  EXPECT_NEAR(right_edge, rdiv->content_x() + rdiv->content_width(), 0.01f);
}

TEST(LayoutTest, PercentageHeightChainResolvesAgainstViewport)
{
  // html/body/div { height: 100% } must resolve against the viewport height,
  // not collapse to the content height (regression: bing's whole page rendered
  // as a thin dark strip because the height:100% chain was ignored).
  auto doc = html::Parser("<html><head><style>"
                          "html,body{height:100%;margin:0}"
                          ".fill{height:100%}"
                          "</style></head><body><div class=\"fill\">x</div></body></html>")
                 .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800, 600);
  ASSERT_NE(root, nullptr);
  // html height resolves to the viewport height.
  EXPECT_NEAR(root->height, 600.0f, 0.5f);
  ASSERT_EQ(root->children.size(), 1u);
  const LayoutBox* body = root->children[0].get();
  EXPECT_NEAR(body->height, 600.0f, 0.5f);
  ASSERT_EQ(body->children.size(), 1u);
  const LayoutBox* fill = body->children[0].get();
  EXPECT_NEAR(fill->height, 600.0f, 0.5f);
}

TEST(LayoutTest, PercentageHeightAgainstAutoContainingBlockIsAuto)
{
  // A percentage height must be treated as auto when the containing block's
  // height is not definite (CSS 2.2 §10.5).
  auto doc =
      html::Parser("<body><div><div id=\"pct\" style=\"height:50%\">x</div></div></body>").Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800, 600);
  ASSERT_NE(root, nullptr);
  dom::Element* pct = dom::QuerySelector(*doc, "#pct");
  ASSERT_NE(pct, nullptr);
  const LayoutBox* box = FindBox(*root, "#pct", *doc);
  ASSERT_NE(box, nullptr);
  // The percentage height is ignored (auto): the box is only as tall as its
  // text line, not 50% of anything.
  EXPECT_LT(box->height, 100.0f);
}

TEST(LayoutTest, AbsoluteLeftPercentageCentersAgainstContainingBlock)
{
  // Baidu's homepage logo: position:absolute; left:50%; margin-left:-135px.
  auto doc =
      html::Parser("<body><div id=\"host\" style=\"position:relative;width:400px;height:200px\">"
                   "<img id=\"logo\" style=\"position:absolute;left:50%;margin-left:-50px;"
                   "width:100px;height:40px\">"
                   "</div></body>")
          .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800, 600);

  const LayoutBox* host = FindBox(*root, "#host", *doc);
  ASSERT_NE(host, nullptr);
  ASSERT_EQ(host->positioned_children.size(), 1u);
  const LayoutBox* logo = host->positioned_children[0].get();
  // left:50% of 400 = 200, plus margin-left:-50 → border-box x = host.x + 150.
  EXPECT_NEAR(logo->x, host->x + 150.0f, 0.5f);
}

TEST(LayoutTest, BlockTextareaShowsDataPlaceholder)
{
  // Baidu's `#chat-textarea { display:block }` with a data-* placeholder.
  Page page = Build("<body><textarea id=\"chat\" style=\"display:block;width:200px\" "
                    "data-ai-placeholder=\"搜一下\"></textarea></body>");
  const LayoutBox* box = FindBox(*page.root, "#chat", *page.doc);
  ASSERT_NE(box, nullptr);
  ASSERT_FALSE(box->lines.empty());
  ASSERT_FALSE(box->lines.front().runs.empty());
  EXPECT_EQ(box->lines.front().runs.front().text, "搜一下");
}

// The UA control chrome is a stylesheet rule now, so `border: none` clears it
// and the used border width becomes 0 (CSS Backgrounds 3 §4.3).  baidu.com's
// search textarea is an explicitly borderless <textarea>.
TEST(LayoutTest, AuthorBorderNoneClearsTheUaControlBorder)
{
  Page page =
      Build("<body><textarea id=\"plain\" style=\"display:block\"></textarea>"
            "<textarea id=\"bare\" style=\"display:block;border: none\"></textarea></body>");
  const LayoutBox* plain = FindBox(*page.root, "#plain", *page.doc);
  ASSERT_NE(plain, nullptr);
  EXPECT_FLOAT_EQ(plain->border_top, 1.0f);
  const LayoutBox* bare = FindBox(*page.root, "#bare", *page.doc);
  ASSERT_NE(bare, nullptr);
  EXPECT_FLOAT_EQ(bare->border_top, 0.0f);
  EXPECT_FLOAT_EQ(bare->border_left, 0.0f);
  EXPECT_FLOAT_EQ(bare->border_right, 0.0f);
}

TEST(LayoutTest, HiddenInputDoesNotProduceABox)
{
  Page page = Build("<body><input type=\"hidden\" name=\"ie\" value=\"utf-8\">"
                    "<input id=\"kw\" type=\"text\"></body>");
  EXPECT_EQ(FindBox(*page.root, "input", *page.doc), nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* kw = FindInlineBlock(*page.root, dom::QuerySelector(*page.doc, "#kw"), holder);
  EXPECT_NE(kw, nullptr);
}

// Regression: every <input> used to be laid out as one fixed-width text box, so
// a checkbox, radio, slider, colour well, file picker and submit button all
// rendered as 170px white fields.  The widget kind decides the geometry now
// (WHATWG HTML §15.5 Widgets).
TEST(LayoutTest, ClassifyFormControlCoversEveryState)
{
  struct Case
  {
    const char* markup; // one element, carrying id="target"
    FormControlKind expected;
  };
  const Case cases[] = {
      // §4.10.5.3: the missing value default is the Text state.
      {"<input id=\"target\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"\">", FormControlKind::kText},
      // §4.10.5.3: the invalid value default is the Text state as well.
      {"<input id=\"target\" type=\"foo\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"text\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"TeXt\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"search\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"tel\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"url\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"email\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"password\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"number\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"date\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"month\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"week\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"time\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"datetime-local\">", FormControlKind::kText},
      {"<input id=\"target\" type=\"hidden\">", FormControlKind::kHidden},
      // The `type` attribute is ASCII case-insensitive (§4.10.5.3), which this
      // engine's attribute selectors cannot express -- hence classification in
      // code.
      {"<input id=\"target\" TYPE=\"HIDDEN\">", FormControlKind::kHidden},
      {"<input id=\"target\" type=\"CHECKBOX\">", FormControlKind::kCheckbox},
      {"<input id=\"target\" type=\"checkbox\">", FormControlKind::kCheckbox},
      {"<input id=\"target\" type=\"radio\">", FormControlKind::kRadio},
      {"<input id=\"target\" type=\"range\">", FormControlKind::kRange},
      {"<input id=\"target\" type=\"color\">", FormControlKind::kColor},
      {"<input id=\"target\" type=\"file\">", FormControlKind::kFile},
      {"<input id=\"target\" type=\"submit\">", FormControlKind::kButton},
      {"<input id=\"target\" type=\"reset\">", FormControlKind::kButton},
      {"<input id=\"target\" type=\"button\">", FormControlKind::kButton},
      // The Image Button state is a submit button that shows an image.
      {"<input id=\"target\" type=\"image\">", FormControlKind::kButton},
      {"<button id=\"target\">Go</button>", FormControlKind::kButton},
      {"<select id=\"target\"><option>a</option></select>", FormControlKind::kSelect},
      {"<textarea id=\"target\"></textarea>", FormControlKind::kTextArea},
      {"<div id=\"target\"></div>", FormControlKind::kNone},
  };
  for (const Case& c : cases) {
    auto doc = html::Parser(std::string("<body>") + c.markup + "</body>").Parse();
    dom::Element* element = dom::QuerySelector(*doc, "#target");
    ASSERT_NE(element, nullptr) << c.markup;
    EXPECT_EQ(ClassifyFormControl(*element), c.expected) << c.markup;
  }
}

// §15.3.10's last rule: every rendered <input> except the Hidden and Image
// Button states has an inner display type of flow-root; no other widget gets it
// from that rule.
TEST(LayoutTest, FlowRootInnerDisplayClassification)
{
  struct Case
  {
    const char* markup;
    bool expected;
  };
  const Case cases[] = {
      {"<input id=\"target\" type=\"text\">", true},
      {"<input id=\"target\" type=\"checkbox\">", true},
      {"<input id=\"target\" type=\"submit\">", true},
      {"<input id=\"target\">", true},
      {"<input id=\"target\" type=\"hidden\">", false},
      {"<input id=\"target\" type=\"image\">", false},
      {"<button id=\"target\">Go</button>", false},
      {"<select id=\"target\"><option>a</option></select>", false},
      {"<textarea id=\"target\"></textarea>", false},
      {"<div id=\"target\"></div>", false},
  };
  for (const Case& c : cases) {
    auto doc = html::Parser(std::string("<body>") + c.markup + "</body>").Parse();
    dom::Element* element = dom::QuerySelector(*doc, "#target");
    ASSERT_NE(element, nullptr) << c.markup;
    EXPECT_EQ(HasFlowRootInnerDisplay(*element), c.expected) << c.markup;
  }
}

// §15.5.6: a text control's inline size comes from the converting-a-character-
// width-to-pixels algorithm over `size` (default 20), not from a constant.  With
// no font registry the monospace fallback makes the average and the maximum
// character width the font size, so the content width is size * font-size.
TEST(LayoutTest, TextControlWidthComesFromSizeAttribute)
{
  Page page = Build("<body style=\"margin:0\"><input id=\"def\" type=\"text\">"
                    "<input id=\"twenty\" type=\"text\" size=\"20\">"
                    "<input id=\"ten\" type=\"text\" size=\"10\">"
                    "<input id=\"bogus\" type=\"text\" size=\"bogus\"></body>");
  const LayoutBox* def = FindControl(page, "#def");
  const LayoutBox* twenty = FindControl(page, "#twenty");
  const LayoutBox* ten = FindControl(page, "#ten");
  const LayoutBox* bogus = FindControl(page, "#bogus");
  ASSERT_NE(def, nullptr);
  ASSERT_NE(twenty, nullptr);
  ASSERT_NE(ten, nullptr);
  ASSERT_NE(bogus, nullptr);
  EXPECT_EQ(def->form_control, FormControlKind::kText);
  // An absent and an unparsable `size` both mean 20 characters.
  EXPECT_FLOAT_EQ(def->width, twenty->width);
  EXPECT_FLOAT_EQ(bogus->width, twenty->width);
  const float font_size = twenty->style.font_size;
  EXPECT_FLOAT_EQ(twenty->width, 20.0f * font_size + ChromeWidth(*twenty));
  EXPECT_FLOAT_EQ(ten->width, 10.0f * font_size + ChromeWidth(*ten));
  // Ten characters narrower is visibly narrower.
  EXPECT_LT(ten->width, twenty->width - 100.0f);
}

// The text-entry kinds share the text field's geometry: an unknown `type` is the
// Text state, so it is not a widget of its own.
TEST(LayoutTest, UnknownTypeIsATextControl)
{
  Page page = Build("<body style=\"margin:0\"><input id=\"weird\" type=\"foo\">"
                    "<input id=\"text\" type=\"text\"></body>");
  const LayoutBox* weird = FindControl(page, "#weird");
  const LayoutBox* text = FindControl(page, "#text");
  ASSERT_NE(weird, nullptr);
  ASSERT_NE(text, nullptr);
  EXPECT_EQ(weird->form_control, FormControlKind::kText);
  EXPECT_FLOAT_EQ(weird->width, text->width);
}

// §15.5.10: a checkbox and a radio button are a native box of their own size
// (13x13 border box) with no text run -- the tick and the dot are painted from
// LayoutBox::form_control.
TEST(LayoutTest, CheckboxAndRadioAreThirteenPixelBoxes)
{
  Page page = Build("<body style=\"margin:0\"><input id=\"cb\" type=\"checkbox\" value=\"yes\">"
                    "<input id=\"rb\" type=\"radio\"></body>");
  const LayoutBox* cb = FindControl(page, "#cb");
  const LayoutBox* rb = FindControl(page, "#rb");
  ASSERT_NE(cb, nullptr);
  ASSERT_NE(rb, nullptr);
  EXPECT_EQ(cb->form_control, FormControlKind::kCheckbox);
  EXPECT_EQ(rb->form_control, FormControlKind::kRadio);
  EXPECT_FLOAT_EQ(cb->width, 13.0f);
  EXPECT_FLOAT_EQ(cb->height, 13.0f);
  EXPECT_FLOAT_EQ(rb->width, 13.0f);
  EXPECT_FLOAT_EQ(rb->height, 13.0f);
  // A `value` attribute is not shown next to the box.
  EXPECT_TRUE(cb->lines.empty());
}

// An upper-case TYPE (which the case-sensitive UA sheet rule misses) must still
// classify -- and therefore size -- as its state.
TEST(LayoutTest, UpperCaseTypeAttributeClassifiesTheSame)
{
  Page page = Build("<body style=\"margin:0\"><input id=\"up\" TYPE=\"CHECKBOX\"></body>");
  const LayoutBox* up = FindControl(page, "#up");
  ASSERT_NE(up, nullptr);
  EXPECT_EQ(up->form_control, FormControlKind::kCheckbox);
  EXPECT_FLOAT_EQ(up->width, 13.0f);
  EXPECT_FLOAT_EQ(up->height, 13.0f);
}

// The `checked` / `disabled` attributes are carried on the box: paint draws the
// tick of a checked box, the browser layer toggles the state.
TEST(LayoutTest, CheckboxCarriesCheckedAndDisabledAttributes)
{
  Page page = Build("<body style=\"margin:0\"><input id=\"on\" type=\"checkbox\" checked disabled>"
                    "<input id=\"off\" type=\"checkbox\"></body>");
  const LayoutBox* on = FindControl(page, "#on");
  const LayoutBox* off = FindControl(page, "#off");
  ASSERT_NE(on, nullptr);
  ASSERT_NE(off, nullptr);
  EXPECT_TRUE(on->form_control_checked);
  EXPECT_TRUE(on->form_control_disabled);
  EXPECT_FALSE(off->form_control_checked);
  EXPECT_FALSE(off->form_control_disabled);
}

// §15.5.17: a textarea's effective width is `cols` characters and its effective
// height `rows` lines, defaulting to 20 columns and 2 rows.  Rendering a value
// with line breaks over several lines is Wave 2 (see the PARTIALLY IMPLEMENTED
// note on BuildFormControl).
TEST(LayoutTest, TextAreaGeometryComesFromRowsAndCols)
{
  Page page =
      Build("<body style=\"margin:0\"><textarea id=\"ta\" rows=\"3\" cols=\"15\">x</textarea>"
            "<textarea id=\"def\"></textarea></body>");
  const LayoutBox* ta = FindControl(page, "#ta");
  const LayoutBox* def = FindControl(page, "#def");
  ASSERT_NE(ta, nullptr);
  ASSERT_NE(def, nullptr);
  EXPECT_EQ(ta->form_control, FormControlKind::kTextArea);
  const float font_size = ta->style.font_size;
  EXPECT_FLOAT_EQ(ta->width, 15.0f * font_size + ChromeWidth(*ta));
  EXPECT_FLOAT_EQ(ta->height, 3.0f * ta->style.line_height + ChromeHeight(*ta));
  EXPECT_FLOAT_EQ(def->width, 20.0f * font_size + ChromeWidth(*def));
  EXPECT_FLOAT_EQ(def->height, 2.0f * def->style.line_height + ChromeHeight(*def));
  // More columns is wider, more rows is taller.
  EXPECT_GT(def->width, ta->width);
  EXPECT_GT(ta->height, def->height);
}

// §15.5.16: a select is as wide as its widest option label plus the drop-down
// arrow area, one row high as a drop-down box, `size` rows high as a list box.
TEST(LayoutTest, SelectGeometryComesFromOptionLabelsAndSize)
{
  Page page = Build("<body style=\"margin:0\">"
                    "<select id=\"short\"><option>a</option></select>"
                    "<select id=\"long\"><option>a</option><option>abcdefghij</option></select>"
                    "<select id=\"list\" size=\"4\"><option>a</option></select>"
                    "</body>");
  const LayoutBox* short_select = FindControl(page, "#short");
  const LayoutBox* long_select = FindControl(page, "#long");
  const LayoutBox* list_select = FindControl(page, "#list");
  ASSERT_NE(short_select, nullptr);
  ASSERT_NE(long_select, nullptr);
  ASSERT_NE(list_select, nullptr);
  EXPECT_EQ(short_select->form_control, FormControlKind::kSelect);
  EXPECT_EQ(list_select->form_control, FormControlKind::kSelect);
  // The widest label decides the width: 10 characters against 1.
  EXPECT_FLOAT_EQ(long_select->width - short_select->width, 9.0f * long_select->style.font_size);
  // The shown label is the control's text run.
  ASSERT_FALSE(long_select->lines.empty());
  ASSERT_FALSE(long_select->lines.front().runs.empty());
  EXPECT_EQ(long_select->lines.front().runs.front().text, "a");
  // A drop-down box is one row; a list box shows `size` rows.
  EXPECT_FLOAT_EQ(short_select->height,
                  short_select->style.line_height + ChromeHeight(*short_select));
  EXPECT_FLOAT_EQ(list_select->height,
                  4.0f * list_select->style.line_height + ChromeHeight(*list_select));
}

// §15.5.8 / §15.5.9 / §15.5.11: the slider, the colour well and the file control
// each get their own native geometry instead of the text field's.  The slider
// and colour well still have no drawn innards, so they show the sanitized value
// as a text run; the file control shows none (no file is selected).
TEST(LayoutTest, RangeColorAndFileControlsHaveNativeGeometry)
{
  Page page = Build("<body style=\"margin:0\"><input id=\"rg\" type=\"range\">"
                    "<input id=\"cl\" type=\"color\">"
                    "<input id=\"fl\" type=\"file\"></body>");
  const LayoutBox* range = FindControl(page, "#rg");
  const LayoutBox* color = FindControl(page, "#cl");
  const LayoutBox* file = FindControl(page, "#fl");
  ASSERT_NE(range, nullptr);
  ASSERT_NE(color, nullptr);
  ASSERT_NE(file, nullptr);
  EXPECT_EQ(range->form_control, FormControlKind::kRange);
  // These native widget sizes are stated as *border-box* sizes (see
  // form_control.h): the chrome is inside the target, not added on top of it,
  // exactly as for the 13x13 checkbox and the 64x32 colour well below.
  EXPECT_FLOAT_EQ(range->width, 12.0f * range->style.font_size);
  EXPECT_FLOAT_EQ(range->height, 1.5f * range->style.font_size);
  EXPECT_EQ(color->form_control, FormControlKind::kColor);
  EXPECT_FLOAT_EQ(color->width, 64.0f);
  EXPECT_FLOAT_EQ(color->height, 32.0f);
  EXPECT_EQ(file->form_control, FormControlKind::kFile);
  EXPECT_FLOAT_EQ(file->width, 17.7f * file->style.font_size);
  // No `value` attribute: the sanitized values are the range default (50) and
  // opaque black.
  ASSERT_FALSE(range->lines.empty());
  ASSERT_FALSE(range->lines.front().runs.empty());
  EXPECT_EQ(range->lines.front().runs.front().text, "50");
  ASSERT_FALSE(color->lines.empty());
  ASSERT_FALSE(color->lines.front().runs.empty());
  EXPECT_EQ(color->lines.front().runs.front().text, "#000000");
  EXPECT_TRUE(file->lines.empty());
}

// The control's text is the current (sanitized) value, not the raw `value`
// content attribute: an invalid number shows nothing, a range shows its clamped
// and step-aligned value, a colour well shows the normalized simple colour, and
// a URL drops its surrounding whitespace.
TEST(LayoutTest, FormControlTextUsesSanitizedInputValue)
{
  Page page = Build("<body style=\"margin:0\">"
                    "<input id=\"num\" type=\"number\" value=\"abc\">"
                    "<input id=\"rng\" type=\"range\" min=\"10\" max=\"20\" value=\"99\">"
                    "<input id=\"colour\" type=\"color\" value=\"RED\">"
                    "<input id=\"url\" type=\"url\" value=\"  https://x.test/a  \">"
                    "</body>");
  const LayoutBox* number = FindControl(page, "#num");
  const LayoutBox* range = FindControl(page, "#rng");
  const LayoutBox* colour = FindControl(page, "#colour");
  const LayoutBox* url = FindControl(page, "#url");
  ASSERT_NE(number, nullptr);
  ASSERT_NE(range, nullptr);
  ASSERT_NE(colour, nullptr);
  ASSERT_NE(url, nullptr);
  // Text controls always have a (possibly zero-width) run so the caret and
  // input method exist; the sanitized value is empty, so the run must be empty
  // and the raw attribute must not be rendered.
  ASSERT_FALSE(number->lines.empty());
  ASSERT_FALSE(number->lines.front().runs.empty());
  EXPECT_TRUE(number->lines.front().runs.front().text.empty())
      << "an invalid number must not render its raw attribute";
  ASSERT_FALSE(range->lines.empty());
  ASSERT_FALSE(range->lines.front().runs.empty());
  EXPECT_EQ(range->lines.front().runs.front().text, "20");
  ASSERT_FALSE(colour->lines.empty());
  ASSERT_FALSE(colour->lines.front().runs.empty());
  EXPECT_EQ(colour->lines.front().runs.front().text, "#ff0000");
  ASSERT_FALSE(url->lines.empty());
  ASSERT_FALSE(url->lines.front().runs.empty());
  EXPECT_EQ(url->lines.front().runs.front().text, "https://x.test/a");
}

TEST(LayoutTest, AutoSizedControlsContributeTheirUsedWidthInsideInlineBlocks)
{
  for (const std::string control : {"<input id='c' type='submit' value='Find images'>",
                                    "<input id='c' type='reset'>",
                                    "<input id='c' type='button' value='查找'>",
                                    "<input id='c' size='7'>",
                                    "<textarea id='c' cols='8'></textarea>",
                                    "<select id='c'><option>longer</option></select>",
                                    "<input id='c' type='checkbox'>",
                                    "<input id='c' type='color'>",
                                    "<input id='c' type='range'>",
                                    "<input id='c' type='file'>"}) {
    SCOPED_TRACE(control);
    const auto page = Build("<style>body{margin:0}span{display:inline-block}"
                            "b{display:block;border:1px solid}</style><body>"
                            "<span id='wrap'><b>" +
                            control + "</b></span><span id='next'>after</span></body>");
    const auto* wrap = FindControl(page, "#wrap");
    const auto* widget = FindControl(page, "#c");
    const auto* next = FindControl(page, "#next");
    ASSERT_NE(wrap, nullptr);
    ASSERT_NE(widget, nullptr);
    ASSERT_NE(next, nullptr);
    EXPECT_FLOAT_EQ(wrap->width, widget->width + 2);
    EXPECT_GE(next->x, widget->x + widget->width);
  }
}

TEST(LayoutTest, ButtonInputAlignsItsLabelInsideTheContentBox)
{
  const auto page = Build("<style>input{font-size:12px;width:130px;height:36px;margin:5px;"
                          "padding:2px 7px}</style><body>"
                          "<input type='submit' id='c' value='Find'>"
                          "<input type='button' id='r' value='More' style='text-align:right'>");
  for (const bool centered : {true, false}) {
    const auto* button = FindControl(page, centered ? "#c" : "#r");
    ASSERT_NE(button, nullptr);
    ASSERT_FALSE(button->lines.empty());
    ASSERT_FALSE(button->lines.front().runs.empty());
    const auto& label = button->lines.front().runs.front();
    EXPECT_FLOAT_EQ(label.x,
                    button->content_x() +
                        (button->content_width() - label.width) * (centered ? 0.5f : 1));
    EXPECT_FLOAT_EQ(label.y + label.font_size / 2,
                    button->content_y() + button->content_height() / 2);
  }
}

// §15.5.4 / §15.5.12: <button> and input[type=submit|reset|button] are buttons;
// the label is the `value` attribute or the element's own content, and button
// layout shrink-wraps it.
TEST(LayoutTest, ButtonAndSubmitInputAreButtons)
{
  Page page = Build("<body style=\"margin:0\"><button id=\"be\">Press</button>"
                    "<input id=\"su\" type=\"submit\" value=\"Send\">"
                    "<input id=\"rs\" type=\"reset\"></body>");
  const LayoutBox* button = FindControl(page, "#be");
  const LayoutBox* submit = FindControl(page, "#su");
  const LayoutBox* reset = FindControl(page, "#rs");
  ASSERT_NE(button, nullptr);
  ASSERT_NE(submit, nullptr);
  ASSERT_NE(reset, nullptr);
  EXPECT_EQ(button->form_control, FormControlKind::kButton);
  EXPECT_EQ(submit->form_control, FormControlKind::kButton);
  EXPECT_EQ(reset->form_control, FormControlKind::kButton);
  ASSERT_FALSE(button->lines.empty());
  ASSERT_FALSE(button->lines.front().runs.empty());
  EXPECT_EQ(button->lines.front().runs.front().text, "Press");
  ASSERT_FALSE(submit->lines.empty());
  ASSERT_FALSE(submit->lines.front().runs.empty());
  EXPECT_EQ(submit->lines.front().runs.front().text, "Send");
  // The implementation-defined label of a submit input without `value`.
  ASSERT_FALSE(reset->lines.empty());
  ASSERT_FALSE(reset->lines.front().runs.empty());
  EXPECT_EQ(reset->lines.front().runs.front().text, "Reset");
  // A button shrink-wraps: it is not a text field of the size=20 width.
  EXPECT_LT(submit->width, 150.0f);
}

// §15.3.10: input[type=hidden] generates no box at all, on every layout path
// that builds a form control -- inline, block-level, and (the path that used to
// dereference the box) inside a line of inline items.
TEST(LayoutTest, HiddenInputProducesNoBoxOnEveryPath)
{
  // Inline, next to a text input.
  {
    Page page = Build("<body style=\"margin:0\"><input type=\"hidden\" name=\"ie\">"
                      "<input id=\"kw\" type=\"text\"></body>");
    const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
    ASSERT_NE(body, nullptr);
    // Only the text input becomes an atomic inline box.
    EXPECT_EQ(CountAtomicBoxes(*body), 1u);
    EXPECT_NE(FindControl(page, "#kw"), nullptr);
  }
  // Upper-case TYPE=HIDDEN: the UA sheet's `input[type="hidden"]` is
  // case-sensitive, so this reaches layout as a visible control without the code
  // path classification.
  {
    Page page = Build("<body style=\"margin:0\"><input TYPE=\"HIDDEN\">"
                      "<span>x</span></body>");
    const LayoutBox* body = FindBox(*page.root, "body", *page.doc);
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(CountAtomicBoxes(*body), 0u);
  }
  // Block-level (display:block): the box is dropped and the following sibling is
  // laid out as if the hidden input were not there.
  {
    Page page = Build("<body style=\"margin:0\"><div id=\"host\">"
                      "<input type=\"hidden\" style=\"display:block\">"
                      "<div id=\"after\" style=\"height:20px\"></div></div></body>");
    const LayoutBox* host = FindBox(*page.root, "#host", *page.doc);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(host->children.size(), 1u);
    EXPECT_EQ(host->children[0]->element, dom::QuerySelector(*page.doc, "#after"));
    EXPECT_FLOAT_EQ(host->children[0]->y, host->content_y());
  }
  // The same, with the upper-case spelling that the UA sheet misses.
  {
    Page page = Build("<body style=\"margin:0\"><div id=\"host\">"
                      "<input TYPE=\"HIDDEN\" style=\"display:block\"></div></body>");
    const LayoutBox* host = FindBox(*page.root, "#host", *page.doc);
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(host->children.empty());
  }
}

// The hint text of an empty text control: the standard `placeholder` attribute
// (greyed), and a `value` always wins over it.
TEST(LayoutTest, EmptyTextControlShowsPlaceholder)
{
  Page page = Build("<body style=\"margin:0\"><input id=\"ph\" placeholder=\"Search\">"
                    "<input id=\"filled\" placeholder=\"Search\" value=\"typing\"></body>");
  const LayoutBox* placeholder = FindControl(page, "#ph");
  const LayoutBox* filled = FindControl(page, "#filled");
  ASSERT_NE(placeholder, nullptr);
  ASSERT_NE(filled, nullptr);
  ASSERT_FALSE(placeholder->lines.empty());
  ASSERT_FALSE(placeholder->lines.front().runs.empty());
  const TextRun& hint = placeholder->lines.front().runs.front();
  EXPECT_EQ(hint.text, "Search");
  const css::Color hint_color = css::Color{160, 160, 160, 255};
  EXPECT_EQ(hint.color, hint_color);
  ASSERT_FALSE(filled->lines.empty());
  ASSERT_FALSE(filled->lines.front().runs.empty());
  EXPECT_EQ(filled->lines.front().runs.front().text, "typing");
}

// The control's value/label text run takes the computed `color` (kaom.net's
// submit button is .form_2 { color:#fff } on a dark face: the run used to be
// hardcoded black, drawing black-on-navy).
TEST(LayoutTest, FormControlTextUsesComputedColor)
{
  Page page =
      Build("<body><button id=\"b\" style=\"color:#ffffff;background:#2a3c54\">go</button>"
            "<input id=\"s\" type=\"submit\" value=\"send\" style=\"color:#ff0000\"></body>");
  const auto control_box = [&page](const char* selector) -> const LayoutBox* {
    const dom::Element* element = dom::QuerySelector(*page.doc, selector);
    if (element == nullptr) {
      return nullptr;
    }
    const InlineBox* holder = nullptr;
    return FindInlineBlock(*page.root, element, holder);
  };
  const LayoutBox* button = control_box("#b");
  ASSERT_NE(button, nullptr);
  ASSERT_FALSE(button->lines.empty());
  ASSERT_FALSE(button->lines.front().runs.empty());
  EXPECT_EQ(button->lines.front().runs.front().color, (css::Color{255, 255, 255, 255}));
  const LayoutBox* submit = control_box("#s");
  ASSERT_NE(submit, nullptr);
  ASSERT_FALSE(submit->lines.empty());
  ASSERT_FALSE(submit->lines.front().runs.empty());
  EXPECT_EQ(submit->lines.front().runs.front().color, (css::Color{255, 0, 0, 255}));
}

// <input type="password"> masks its value (WHATWG §15.5.6): the run text is
// one U+2022 bullet per CODE POINT (a CJK character masks to one bullet, not
// three bytes' worth), and the placeholder stays in the clear like browsers
// show it.
TEST(LayoutTest, PasswordValueRendersMasked)
{
  const std::string bullet = "\xE2\x80\xA2"; // U+2022
  Page page = Build("<body style=\"margin:0\">"
                    "<input id=\"pw\" type=\"password\" value=\"abc\">"
                    "<input id=\"cjk\" type=\"password\" value=\"\u5bc6\u7801x\">"
                    "<input id=\"hint\" type=\"password\" placeholder=\"Pass\"></body>");
  const LayoutBox* pw = FindControl(page, "#pw");
  const LayoutBox* cjk = FindControl(page, "#cjk");
  const LayoutBox* hint = FindControl(page, "#hint");
  ASSERT_NE(pw, nullptr);
  ASSERT_NE(cjk, nullptr);
  ASSERT_NE(hint, nullptr);
  ASSERT_FALSE(pw->lines.empty());
  ASSERT_FALSE(pw->lines.front().runs.empty());
  EXPECT_EQ(pw->lines.front().runs.front().text, bullet + bullet + bullet);
  ASSERT_FALSE(cjk->lines.empty());
  ASSERT_FALSE(cjk->lines.front().runs.empty());
  // Two CJK code points + one ASCII letter = three bullets.
  EXPECT_EQ(cjk->lines.front().runs.front().text, bullet + bullet + bullet);
  ASSERT_FALSE(hint->lines.empty());
  ASSERT_FALSE(hint->lines.front().runs.empty());
  EXPECT_EQ(hint->lines.front().runs.front().text, "Pass");
}

TEST(LayoutTest, AbsoluteReplacedUsesPresentationalSize)
{
  // Baidu's logo: <img width=270 height=129 style="position:absolute;left:50%">
  // with no CSS width/height.  The HTML attributes are the used size.
  auto doc =
      html::Parser("<body><div id=\"host\" style=\"position:relative;width:400px;height:200px\">"
                   "<img id=\"logo\" width=\"270\" height=\"129\" "
                   "style=\"position:absolute;left:50%;margin-left:-135px\">"
                   "</div></body>")
          .Parse();
  style::StyleEngine styles;
  styles.ApplyStyles(*doc);
  layout::LayoutEngine engine(styles);
  auto root = engine.BuildLayoutTree(*doc, 800, 600);
  const LayoutBox* host = FindBox(*root, "#host", *doc);
  ASSERT_NE(host, nullptr);
  ASSERT_EQ(host->positioned_children.size(), 1u);
  const LayoutBox* logo = host->positioned_children[0].get();
  EXPECT_NEAR(logo->width, 270.0f, 0.5f);
  EXPECT_NEAR(logo->height, 129.0f, 0.5f);
  EXPECT_NEAR(logo->x, host->x + 65.0f, 0.5f); // 50% of 400 - 135
}

TEST(LayoutTest, BlockMinHeightIsHonored)
{
  // #head { min-height:768px } must stretch the box even when its in-flow
  // content is shorter (Baidu's homepage chrome).
  Page page = Build("<body><div id=\"head\" style=\"min-height:200px\">x</div></body>");
  const LayoutBox* head = FindBox(*page.root, "#head", *page.doc);
  ASSERT_NE(head, nullptr);
  EXPECT_GE(head->height, 200.0f);
}

// A bare text node directly inside a flex container becomes an anonymous flex
// item (CSS Flexbox 1 §4) carrying the container's computed style.  Without
// this the text child is dropped and the box paints empty (regression: the
// acxun.github.io .contact-btn pills rendered as empty rounded boxes).
TEST(LayoutTest, FlexContainerTextIsAnonymousFlexItem)
{
  Page page = Build("<body><a id=\"btn\" style=\"display:inline-flex;padding:0 24px;"
                    "min-height:40px\">Email</a></body>");
  const dom::Element* btn_el = dom::QuerySelector(*page.doc, "#btn");
  ASSERT_NE(btn_el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* btn = FindInlineBlock(*page.root, btn_el, holder);
  ASSERT_NE(btn, nullptr);
  ASSERT_EQ(btn->children.size(), 1u);
  const LayoutBox* text_box = btn->children[0].get();
  ASSERT_GE(text_box->lines.size(), 1u);
  ASSERT_FALSE(text_box->lines[0].runs.empty());
  EXPECT_EQ(text_box->lines[0].runs[0].text, "Email");
}

// A grid container whose single auto column holds a nested grid-container
// item: the auto track sizes to the nested grid's intrinsic (sum-of-tracks)
// width, so the nested grid is laid out at a wide-enough containing width and
// its columns do not collapse (regression: the acxun.github.io hero-grid
// overlapped its two columns, putting the daily quote over the title).
TEST(LayoutTest, NestedGridItemGetsWideEnoughCell)
{
  Page page = Build("<body style=\"margin:0\">"
                    "<div id=\"outer\" style=\"display:grid\">"
                    "  <div style=\"display:grid;grid-template-columns:minmax(0,1fr) "
                    "minmax(300px,.62fr);gap:72px\">"
                    "    <div id=\"a\">A</div>"
                    "    <div id=\"b\">B</div>"
                    "  </div>"
                    "</div></body>");
  const LayoutBox* outer = FindBox(*page.root, "#outer", *page.doc);
  ASSERT_NE(outer, nullptr);
  ASSERT_EQ(outer->children.size(), 1u);
  const LayoutBox* nested = outer->children[0].get();
  ASSERT_NE(nested, nullptr);
  ASSERT_EQ(nested->children.size(), 2u);
  // The two columns must be placed side by side, not overlapping: B starts
  // after A's whole column and the gap.
  EXPECT_GT(nested->children[1]->x, nested->children[0]->x + 72.0f);
}

// Regression: display:none removes the element AND its whole subtree from
// layout (CSS2.2 §9.2.4).  An inline descendant of a hidden element used to
// leak into the line boxes, so a hover-only dropdown menu rendered before
// hover (this made the kaom.net header show all of its hidden menu items).
TEST(LayoutTest, DisplayNoneRemovesInlineDescendants)
{
  Page page = Build("<body style='margin:0'><div id='d'>"
                    "<span id='outer'><span id='hidden' style='display:none'>"
                    "<a href='#'>HIDDEN</a></span></span>"
                    "</div></body>");
  const LayoutBox* d = FindBox(*page.root, "#d", *page.doc);
  ASSERT_NE(d, nullptr);
  std::string text;
  for (const Line& line : d->lines) {
    for (const TextRun& run : line.runs) {
      text += run.text;
    }
  }
  EXPECT_EQ(text.find("HIDDEN"), std::string::npos) << "leaked text: " << text;
}

// Regression: an inline-block with position:relative must still be an atomic
// inline box (CSS2.2 §9.2.2.1), so its position:absolute children are laid out
// relative to it (out of flow) instead of leaking into the parent's lines.
// This is what makes a CSS dropdown (kaom.net's menu) expand correctly.
TEST(LayoutTest, RelativeInlineBlockIsAtomicAndHoldsAbsoluteChildren)
{
  Page page = Build("<body style='margin:0'><div id='host'>"
                    "<span id='dd' style='position:relative;display:inline-block'>"
                    "<button>MENU</button>"
                    "<span id='menu' style='position:absolute;display:block'>ITEM</span>"
                    "</span></div></body>");
  const dom::Element* dd_el = dom::QuerySelector(*page.doc, "#dd");
  ASSERT_NE(dd_el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* dd = FindInlineBlock(*page.root, dd_el, holder);
  ASSERT_NE(dd, nullptr);
  // The absolute menu is a positioned child of the inline-block, not inline
  // content of the host.
  EXPECT_FALSE(dd->positioned_children.empty());
  const LayoutBox* host = FindBox(*page.root, "#host", *page.doc);
  ASSERT_NE(host, nullptr);
  std::string text;
  for (const Line& line : host->lines) {
    for (const TextRun& run : line.runs) {
      text += run.text;
    }
  }
  EXPECT_EQ(text.find("ITEM"), std::string::npos) << "leaked text: " << text;
}

// Regression: an absolutely positioned box whose insets are auto stays at its
// static position (CSS2.2 §10.3.7 / §10.6.4) instead of collapsing onto the
// containing block's origin.  Without this a CSS dropdown menu that has no
// `top` (`position:absolute; right:0`) is painted on top of the navigation bar
// instead of dropping below its trigger button (kaom.net).
TEST(LayoutTest, AbsoluteAutoInsetUsesStaticPositionAfterPrecedingBlocks)
{
  Page page = Build("<body style='margin:0'><div id='host' style='position:relative'>"
                    "<div id='pre' style='height:30px'></div>"
                    "<div id='menu' style='position:absolute;left:0;width:50px;height:20px'>M</div>"
                    "<div id='after' style='height:10px'></div>"
                    "</div></body>");
  const LayoutBox* host = FindBox(*page.root, "#host", *page.doc);
  ASSERT_NE(host, nullptr);
  ASSERT_EQ(host->positioned_children.size(), 1u);
  const LayoutBox* menu = host->positioned_children[0].get();
  // The hypothetical in-flow position is below the preceding 30px block.
  EXPECT_FLOAT_EQ(menu->y, host->content_y() + 30.0f);
  // A specified left inset still wins over the static position.
  EXPECT_FLOAT_EQ(menu->x, host->content_x());
}

// Regression: the dropdown that triggers on hover over an inline-block
// navigation button.  The menu is a block-level absolute box after the button
// line, so its static top is the height of the trigger line -- not 0, which
// would overlap the trigger (kaom.net's 漢語上古音 menu).
TEST(LayoutTest, AbsoluteAutoInsetDropsBelowInlineTrigger)
{
  Page page = Build("<body style='margin:0'><div id='host' style='position:relative;"
                    "display:inline-block'>"
                    "<span id='trigger' style='display:inline-block;width:80px;height:40px'>"
                    "</span>"
                    "<span id='menu' style='position:absolute;right:0;display:block;"
                    "width:100px'>ITEM</span>"
                    "</div></body>");
  const dom::Element* host_el = dom::QuerySelector(*page.doc, "#host");
  ASSERT_NE(host_el, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* host = FindInlineBlock(*page.root, host_el, holder);
  ASSERT_NE(host, nullptr);
  ASSERT_EQ(host->positioned_children.size(), 1u);
  const LayoutBox* menu = host->positioned_children[0].get();
  // The host has only the trigger line in flow, so its content height is the
  // trigger line height; the menu's top margin edge sits exactly there.
  EXPECT_FLOAT_EQ(menu->y, host->content_y() + host->content_height());
  EXPECT_GT(menu->y, host->content_y());
  // right:0 pins the menu's right edge to the host's padding box.
  EXPECT_FLOAT_EQ(menu->x + menu->width, host->x + host->width - host->border_right);
}

// Regressions for auto-height columns (codeberg's header row): a
// column-reverse flex container with height:auto used to flip its children by
// the available WIDTH, putting every item hundreds of pixels down the page,
// and a `flex:2 1 0` item (flex-basis 0) resolved to a 0-height box.
TEST(LayoutTest, ColumnReverseAutoHeightKeepsChildrenAtTheContentTop)
{
  Page page = Build("<style>.col{display:flex;flex-direction:column-reverse;padding:10px}"
                    ".a{height:40px}.b{height:60px}</style>"
                    "<div class=col id=c><div class=a id=x></div><div class=b id=y></div></div>");
  const LayoutBox* c = FindBox(*page.root, "#c", *page.doc);
  const LayoutBox* x = FindBox(*page.root, "#x", *page.doc);
  const LayoutBox* y = FindBox(*page.root, "#y", *page.doc);
  ASSERT_NE(c, nullptr);
  ASSERT_NE(x, nullptr);
  ASSERT_NE(y, nullptr);
  EXPECT_FLOAT_EQ(c->height, 10.0f + 60.0f + 40.0f + 10.0f);
  // column-reverse: the LAST DOM child (60px) sits at the content top, the
  // first (40px) below it.  Both must be inside the container, not flipped
  // 700px down by the container's width.
  EXPECT_FLOAT_EQ(y->y, c->content_y()) << "the last child flows from the content top";
  EXPECT_FLOAT_EQ(x->y, c->content_y() + 60.0f) << "the first child follows it downward";
  EXPECT_LE(x->y + x->height, c->content_y() + c->content_height() + 0.01f);
}

TEST(LayoutTest, AutoHeightColumnFlexBasisZeroItemKeepsItsContentHeight)
{
  Page page =
      Build("<style>.col{display:flex;flex-direction:column}"
            ".it{flex:2 1 0}</style>"
            "<div class=col id=c><div class=it id=t><div style='height:50px'></div></div></div>");
  const LayoutBox* t = FindBox(*page.root, "#t", *page.doc);
  ASSERT_NE(t, nullptr);
  EXPECT_FLOAT_EQ(t->height, 50.0f)
      << "flex-basis:0 cannot resolve in an auto-height column; the content decides";
}

TEST(LayoutTest, AutoHeightColumnItemWithExplicitHeightKeepsIt)
{
  Page page = Build("<style>.col{display:flex;flex-direction:column}"
                    ".it{flex:1 1 0;height:120px}</style>"
                    "<div class=col id=c><div class=it id=t></div></div>");
  const LayoutBox* t = FindBox(*page.root, "#t", *page.doc);
  ASSERT_NE(t, nullptr);
  EXPECT_FLOAT_EQ(t->height, 120.0f) << "a definite height pins the item (the codeberg logo)";
}

// CSS Flexbox 1 §9.9.1: a row flex container's max-content width is the sum
// of its items' outer max-content sizes.  A nested flex item must use that sum
// as its flex base size; measuring only the widest child made baidu.com's
// top nav collapse to its min-content width and wrap into three rows.
TEST(LayoutTest, FlexRowIntrinsicWidthSumsItsItems)
{
  Page page = Build(R"(
<style>
  body { margin: 0; }
  .outer { display: flex; align-items: flex-start; }
  .inner { display: flex; flex-wrap: wrap; flex: 0 1 auto; min-width: 0; }
  .inner a { display: inline-block; width: 60px; height: 10px; flex-shrink: 0; }
  .tail { width: 20px; height: 10px; flex-shrink: 0; }
</style>
<div class="outer"><div class="inner"><a></a><a></a><a></a></div><div class="tail"></div></div>)");
  const LayoutBox* inner = FindBox(*page.root, ".inner", *page.doc);
  ASSERT_NE(inner, nullptr);
  EXPECT_FLOAT_EQ(inner->width, 180.0f) << "all three 60px items fit on one line";
  EXPECT_FLOAT_EQ(inner->height, 10.0f) << "a narrower base width would wrap them";
}

TEST(LayoutTest, FlexItemWithSpecifiedHeightDoesNotGrowToContent)
{
  // CSS 2.2 §10.6.3: a specified height is the used height; taller content
  // overflows.  The flex item path used max(content, specified), so a
  // height:60px wrapper around wrapped content became 94px tall
  // (baidu.com's #s-top-tabs).
  Page page = Build(R"(
<style>
  body { margin: 0; }
  .outer { display: flex; align-items: flex-start; }
  .item { height: 60px; width: 100px; overflow: hidden; }
  .tall { height: 200px; }
</style>
<div class="outer"><div class="item"><div class="tall"></div></div></div>)");
  const LayoutBox* item = FindBox(*page.root, ".item", *page.doc);
  ASSERT_NE(item, nullptr);
  EXPECT_FLOAT_EQ(item->height, 60.0f) << "the specified height is the used height";
  const LayoutBox* tall = FindBox(*page.root, ".tall", *page.doc);
  ASSERT_NE(tall, nullptr);
  EXPECT_FLOAT_EQ(tall->height, 200.0f) << "the content still lays out and overflows";
}

TEST(LayoutTest, FlexItemWithPaddingIsPlacedAtItsMarginBox)
{
  // The item box is built with its margin-box origin at (0,0), i.e. its
  // border box already sits at -border-padding.  Placement must add that
  // back, or padded items land shifted by their padding (baidu.com's top bar
  // started 24px off-screen and the right-hand login area 45px too far left).
  Page page = Build(R"(
<style>
  body { margin: 0; }
  .end { display: flex; justify-content: flex-end; width: 400px; }
  .between { display: flex; justify-content: space-between; width: 400px; }
  .col { display: flex; flex-direction: column; justify-content: flex-end; height: 200px; }
  .padded { width: 100px; padding-left: 45px; height: 10px; }
  .lead { width: 50px; padding-left: 24px; height: 10px; }
  .citem { height: 50px; padding-top: 20px; }
</style>
<div class="end"><div class="padded"></div></div>
<div class="between"><div class="lead"></div><div class="padded"></div></div>
<div class="col"><div class="citem"></div></div>)");
  const LayoutBox* end_item = FindBox(*page.root, ".end .padded", *page.doc);
  ASSERT_NE(end_item, nullptr);
  EXPECT_FLOAT_EQ(end_item->x, 400.0f - 145.0f) << "the border box ends the line";
  const LayoutBox* lead = FindBox(*page.root, ".lead", *page.doc);
  ASSERT_NE(lead, nullptr);
  EXPECT_FLOAT_EQ(lead->x, 0.0f) << "the first item starts the line";
  const LayoutBox* col_item = FindBox(*page.root, ".citem", *page.doc);
  ASSERT_NE(col_item, nullptr);
  const LayoutBox* col = FindBox(*page.root, ".col", *page.doc);
  ASSERT_NE(col, nullptr);
  EXPECT_FLOAT_EQ(col_item->y - col->y, 200.0f - 70.0f) << "same rule on the column main axis";
}

TEST(LayoutTest, FractionalBorderWidthsSnapToDevicePixels)
{
  // CSS Backgrounds 3 §4.1: used border widths snap to whole device pixels --
  // rounded down, but non-zero is at least 1px (Chrome: .5 -> 1, 1.5 -> 1,
  // 2.5 -> 2).  Baidu's search box uses a 1.5px border; keeping the fraction
  // shifted its content by one pixel.
  Page page = Build(R"(
<style>body { margin: 0; } div { width: 10px; height: 10px; }</style>
<div id="half" style="border: .5px solid #000"></div>
<div id="one-half" style="border: 1.5px solid #000"></div>
<div id="two-half" style="border: 2.5px solid #000"></div>
<div id="none" style="border: 1.5px none #000"></div>)");
  const auto border_left = [&](const char* id) {
    const LayoutBox* box = FindBox(*page.root, id, *page.doc);
    EXPECT_NE(box, nullptr) << id;
    return box != nullptr ? box->border_left : -1.0f;
  };
  EXPECT_FLOAT_EQ(border_left("#half"), 1.0f);
  EXPECT_FLOAT_EQ(border_left("#one-half"), 1.0f);
  EXPECT_FLOAT_EQ(border_left("#two-half"), 2.0f);
  EXPECT_FLOAT_EQ(border_left("#none"), 0.0f) << "border-style: none means zero used width";
}

// Text runs carry text-decoration-line (line-through) and the dotted style so
// the paint layer can draw del/s strikethroughs and abbr[title] dotted
// underlines (WHATWG HTML §15.3.4).
TEST(LayoutTest, ModAbbrAndStrikethroughReachTextRuns)
{
  Page page = Build(R"(<body style="margin: 0">
<p id="p"><del>gone</del> <ins>new</ins> <s>old</s> <u>under</u>
<abbr title="tip">ab</abbr></p></body>)");
  const LayoutBox* p = FindBox(*page.root, "#p", *page.doc);
  ASSERT_NE(p, nullptr);
  const TextRun* gone = nullptr;
  const TextRun* added = nullptr;
  const TextRun* old = nullptr;
  const TextRun* under = nullptr;
  const TextRun* abbr = nullptr;
  for (const Line& line : p->lines) {
    for (const TextRun& run : line.runs) {
      if (run.text == "gone") {
        gone = &run;
      } else if (run.text == "new") {
        added = &run;
      } else if (run.text == "old") {
        old = &run;
      } else if (run.text == "under") {
        under = &run;
      } else if (run.text == "ab") {
        abbr = &run;
      }
    }
  }
  ASSERT_NE(gone, nullptr);
  EXPECT_TRUE(gone->line_through);
  EXPECT_FALSE(gone->underline);
  ASSERT_NE(added, nullptr);
  EXPECT_TRUE(added->underline);
  EXPECT_FALSE(added->line_through);
  ASSERT_NE(old, nullptr);
  EXPECT_TRUE(old->line_through);
  ASSERT_NE(under, nullptr);
  EXPECT_TRUE(under->underline);
  ASSERT_NE(abbr, nullptr);
  EXPECT_TRUE(abbr->underline);
  EXPECT_TRUE(abbr->underline_dotted);
}

// <menu> is a block list (WHATWG HTML §15.3.7): the menu box is block-level
// with 40px inline-start padding and disc markers; its <li> children are list
// items reserving the marker gutter.
TEST(LayoutTest, MenuIsABlockListWithMarkers)
{
  Page page = Build(R"(<style>body { margin: 0; }</style>
<body><menu id="menu"><li id="item">entry</li></menu></body>)");
  const LayoutBox* menu = FindBox(*page.root, "#menu", *page.doc);
  const LayoutBox* item = FindBox(*page.root, "#item", *page.doc);
  ASSERT_NE(menu, nullptr);
  ASSERT_NE(item, nullptr);
  EXPECT_FLOAT_EQ(menu->padding_left, 40.0f);
  EXPECT_EQ(item->style.display, style::Display::kListItem);
  EXPECT_GT(item->padding_left, 0.0f) << "list items reserve the marker gutter";
}

// width: fit-content (CSS Sizing 3 §5.1): the box shrink-to-fits its content
// and `margin: 0 auto` centers it in the containing block.
TEST(LayoutTest, FitContentWidthShrinkToFitsAndCentersWithAutoMargins)
{
  Page page = Build(R"(<body style="margin: 0">
<div id="fit" style="width: fit-content; margin: 0 auto">short</div></body>)",
                    800);
  const LayoutBox* fit = FindBox(*page.root, "#fit", *page.doc);
  ASSERT_NE(fit, nullptr);
  EXPECT_GT(fit->width, 0.0f);
  EXPECT_LT(fit->width, 200.0f) << "width: fit-content must not fill the 800px viewport";
  EXPECT_NEAR(fit->x + fit->width / 2.0f, 400.0f, 1.0f);
}

// <dialog> is hidden unless [open] (UA `dialog:not([open]) { display: none }`),
// and an open dialog is absolutely positioned, horizontally centered by
// `margin: auto` with `left: 0; right: 0`, and shrink-to-fits its content.
TEST(LayoutTest, DialogHiddenUntilOpenThenCenteredShrinkToFit)
{
  Page page = Build(R"(<body style="margin: 0">
<dialog id="closed">hidden</dialog>
<dialog id="open" open>hi</dialog></body>)",
                    800);
  EXPECT_EQ(FindBox(*page.root, "#closed", *page.doc), nullptr);

  // Absolutely positioned boxes live in positioned_children, which FindBox
  // does not walk.
  const auto find_any =
      [&](const auto& self, const LayoutBox& box, const dom::Element* el) -> const LayoutBox* {
    if (box.element == el) {
      return &box;
    }
    for (const auto& child : box.children) {
      if (const LayoutBox* found = self(self, *child, el)) {
        return found;
      }
    }
    for (const auto& child : box.positioned_children) {
      if (const LayoutBox* found = self(self, *child, el)) {
        return found;
      }
    }
    for (const auto& f : box.floats) {
      if (const LayoutBox* found = self(self, *f, el)) {
        return found;
      }
    }
    return nullptr;
  };
  dom::Element* open_element = dom::QuerySelector(*page.doc, "#open");
  ASSERT_NE(open_element, nullptr);
  const LayoutBox* open = find_any(find_any, *page.root, open_element);
  ASSERT_NE(open, nullptr);
  EXPECT_LT(open->width, 400.0f) << "width: fit-content keeps the dialog content-sized";
  EXPECT_NEAR(open->x + open->width / 2.0f, 400.0f, 1.0f) << "margin: auto centers the dialog";
}

// <progress> and <meter> are replaced inline boxes: their fallback children
// do not render, the UA default size is 10em x 1em (160x16 at 16px), and a
// decorated gauge carries a border box for the painter.
TEST(LayoutTest, ProgressAndMeterAreReplacedGauges)
{
  Page page = Build(R"(<body style="margin: 0">
<div id="host"><progress id="p" value="25" max="100">fallback</progress><meter id="m">low</meter></div>
<progress id="decorated" style="border: 2px solid #000">hidden</progress></body>)");
  const LayoutBox* host = FindBox(*page.root, "#host", *page.doc);
  ASSERT_NE(host, nullptr);

  const auto find_inline = [&](const dom::Element* el) -> const InlineBox* {
    for (const Line& line : host->lines) {
      for (const InlineBox& ib : line.boxes) {
        if (ib.element == el) {
          return &ib;
        }
      }
    }
    return nullptr;
  };
  const auto count_fallback_text = [](const LayoutBox& box, const auto& self) -> int {
    int found = 0;
    for (const Line& line : box.lines) {
      for (const TextRun& run : line.runs) {
        if (run.text.find("fallback") != std::string::npos ||
            run.text.find("low") != std::string::npos ||
            run.text.find("hidden") != std::string::npos) {
          ++found;
        }
      }
    }
    for (const auto& child : box.children) {
      found += self(*child, self);
    }
    for (const auto& child : box.positioned_children) {
      found += self(*child, self);
    }
    return found;
  };
  EXPECT_EQ(count_fallback_text(*page.root, count_fallback_text), 0)
      << "gauge fallback children must not be laid out as text";

  dom::Element* p = dom::QuerySelector(*page.doc, "#p");
  dom::Element* m = dom::QuerySelector(*page.doc, "#m");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(m, nullptr);
  const InlineBox* p_box = find_inline(p);
  const InlineBox* m_box = find_inline(m);
  ASSERT_NE(p_box, nullptr);
  ASSERT_NE(m_box, nullptr);
  EXPECT_FLOAT_EQ(p_box->width, 160.0f);
  EXPECT_FLOAT_EQ(p_box->height, 16.0f);
  EXPECT_EQ(p_box->image, nullptr);
  EXPECT_FLOAT_EQ(m_box->width, 160.0f);
  EXPECT_FLOAT_EQ(m_box->height, 16.0f);

  // A gauge with its own border/background gets a layout box (like a
  // decorated <img>); its content box stays the 160x16 replaced size.
  dom::Element* decorated = dom::QuerySelector(*page.doc, "#decorated");
  ASSERT_NE(decorated, nullptr);
  const InlineBox* holder = nullptr;
  const LayoutBox* decorated_box = FindInlineBlock(*page.root, decorated, holder);
  ASSERT_NE(decorated_box, nullptr);
  EXPECT_FLOAT_EQ(decorated_box->content_width(), 160.0f);
  EXPECT_FLOAT_EQ(decorated_box->content_height(), 16.0f);
  EXPECT_FLOAT_EQ(decorated_box->width, 164.0f);
}

} // namespace
} // namespace neko::layout
