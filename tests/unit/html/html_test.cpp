#include "neko/dom/query.h"
#include "neko/html/form_validation.h"
#include "neko/html/input_value.h"
#include "neko/html/parser.h"

#include <gtest/gtest.h>
#include <memory>
#include <string>

namespace neko::html {
namespace {

std::unique_ptr<dom::Document> ParseDoc(std::string_view html)
{
  Parser parser(html);
  return parser.Parse();
}

dom::Element* Body(dom::Document& doc)
{
  return dom::QuerySelector(doc, "body");
}

std::string_view ParentTag(const dom::Element* element)
{
  const dom::Node* parent = element != nullptr ? element->parent() : nullptr;
  if (parent == nullptr || parent->node_type() != dom::NodeType::kElement) {
    return "<none>";
  }
  return static_cast<const dom::Element*>(parent)->tag_name();
}

TEST(HtmlTest, NumberConstraintsParseSignedDecimalsAndExponents)
{
  auto doc = ParseDoc("<input type=number min='+.5' max='2.' step='2.5e-1' value='1.25'>");
  auto* input = dom::QuerySelector(*doc, "input");
  ASSERT_NE(input, nullptr);
  EXPECT_TRUE(ValidateControl(*input).state.valid);
  SetInputValue(*input, "-1e-1");
  EXPECT_TRUE(ValidateControl(*input).state.range_underflow);
  SetInputValue(*input, "3E+0");
  EXPECT_TRUE(ValidateControl(*input).state.range_overflow);
  SetInputValue(*input, ".6");
  EXPECT_TRUE(ValidateControl(*input).state.step_mismatch);
  // Number-state value sanitization uses the stricter HTML authoring grammar.
  EXPECT_TRUE(SanitizeInputValue(*input, "+.5").empty());
  EXPECT_TRUE(SanitizeInputValue(*input, "2.").empty());
}

TEST(HtmlTest, InvalidNumberLimitsAreIgnoredAsAWhole)
{
  auto doc = ParseDoc("<input type=number value=1 step=any>");
  auto* input = dom::QuerySelector(*doc, "input");
  ASSERT_NE(input, nullptr);
  for (const auto* text : {"+-2", " 0", "0 ", "0x0", "0e+", "0tail", "0,5", "-1e999", "-inf"}) {
    SCOPED_TRACE(text);
    input->SetAttribute("max", text);
    EXPECT_TRUE(ValidateControl(*input).state.valid);
  }
}

TEST(HtmlTest, NumberSanitizationAndValidationAgreeOnDecimalUnderflow)
{
  auto doc = ParseDoc("<input type=number min=1 step=any required>");
  auto* input = dom::QuerySelector(*doc, "input");
  ASSERT_NE(input, nullptr);
  for (const auto* text : {"1e-310", "1e-9999"}) {
    SCOPED_TRACE(text);
    SetInputValue(*input, text);
    EXPECT_EQ(InputValue(*input), text);
    const auto state = ValidateControl(*input).state;
    EXPECT_TRUE(state.range_underflow);
    EXPECT_FALSE(state.bad_input);
  }
  SetInputValue(*input, "1e9999");
  EXPECT_TRUE(ValidateControl(*input).state.value_missing);
}

TEST(HtmlTest, FullDocumentStructure)
{
  auto doc = ParseDoc("<!DOCTYPE html><html><head><title>Hi</title></head>"
                      "<body><p>Hello</p></body></html>");
  dom::Element* html = doc->document_element();
  ASSERT_NE(html, nullptr);
  EXPECT_EQ(html->tag_name(), "html");
  EXPECT_EQ(doc->Title(), "Hi");

  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "Hello");
}

// 13.2.6.4.1: a DOCTYPE in the initial insertion mode inserts a DocumentType
// node before the document element (document.doctype in the DOM).
TEST(HtmlTest, DoctypeInsertsDocumentTypeNode)
{
  auto doc = ParseDoc("<!DOCTYPE html><html><head></head><body></body></html>");
  ASSERT_NE(doc->first_child(), nullptr);
  ASSERT_EQ(doc->first_child()->node_type(), dom::NodeType::kDocumentType);
  const auto* doctype = static_cast<const dom::DocumentType*>(doc->first_child());
  EXPECT_EQ(doctype->name(), "html");
  EXPECT_EQ(doctype->public_id(), "");
  EXPECT_EQ(doctype->system_id(), "");
  EXPECT_EQ(doctype->node_name(), "html");
  EXPECT_EQ(doctype->ToString(), "<!DOCTYPE html>");
  // The document element follows it in the document's child list.
  std::vector<dom::NodeType> kinds;
  for (const dom::Node* child : doc->ChildNodes()) {
    kinds.push_back(child->node_type());
  }
  ASSERT_EQ(kinds.size(), 2u);
  EXPECT_EQ(kinds[0], dom::NodeType::kDocumentType);
  EXPECT_EQ(kinds[1], dom::NodeType::kElement);
}

TEST(HtmlTest, ImpliedHtmlHeadBody)
{
  auto doc = ParseDoc("hello");
  dom::Element* html = doc->document_element();
  ASSERT_NE(html, nullptr);
  EXPECT_EQ(html->tag_name(), "html");
  EXPECT_EQ(html->child_count(), 2u); // head + body
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->TextContent(), "hello");
}

TEST(HtmlTest, ImpliedPEndTag)
{
  auto doc = ParseDoc("<p>a<p>b");
  const auto ps = dom::QuerySelectorAll(*doc, "p");
  ASSERT_EQ(ps.size(), 2u);
  EXPECT_EQ(ps[0]->TextContent(), "a");
  EXPECT_EQ(ps[1]->TextContent(), "b");
}

// WHATWG 13.2.6 "button scope": the "close a p element" step (run by a
// break-out block start tag such as <div>) only closes an open <p> that is not
// shielded by a <button>.  Here the <p> is still open when <div> starts, but a
// <button> sits between it and the top of the stack, so per spec the <p> must
// NOT be closed: <div> becomes a child of the <button> (still inside the <p>).
TEST(HtmlTest, ButtonScopeShieldsPFromBreakoutDiv)
{
  auto doc = ParseDoc("<p>a<button>b<div>c");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  // Only one <p> was created; it was not split by the break-out <div>.
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "p").size(), 1u);
  // The <p> still contains the <button>, which contains the <div>.  Were the
  // <p> wrongly closed (default scope), <div> would be a sibling of <button>
  // under <body> instead of a descendant of the <button>.
  dom::Element* button = dom::QuerySelector(*p, "button");
  ASSERT_NE(button, nullptr);
  dom::Element* div = dom::QuerySelector(*button, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->TextContent(), "c");
  EXPECT_EQ(p->TextContent(), "abc");
}

// <ol>/<ul>/<li> are NOT button-scope boundaries, so an open <p> inside one is
// still closed by a break-out <div> (the <p> is NOT shielded).  The <div>
// becomes a sibling of the <p> inside that list item.
TEST(HtmlTest, ListItemScopeDoesNotShieldP)
{
  auto doc = ParseDoc("<li><p>a<div>b");
  const auto ps = dom::QuerySelectorAll(*doc, "p");
  ASSERT_EQ(ps.size(), 1u);
  EXPECT_EQ(ps[0]->TextContent(), "a");
  dom::Element* li = dom::QuerySelector(*doc, "li");
  ASSERT_NE(li, nullptr);
  // <div> is a sibling of <p>, both directly inside <li>.
  EXPECT_EQ(li->child_count(), 2u);
  EXPECT_EQ(li->first_child(), static_cast<dom::Node*>(ps[0]));
  dom::Element* div = dom::QuerySelector(*li, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->TextContent(), "b");
}

TEST(HtmlTest, VoidElements)
{
  auto doc = ParseDoc("<div>a<br><img src=\"x.png\">b</div>");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->child_count(), 4u);
  dom::Element* br = dom::QuerySelector(*doc, "br");
  ASSERT_NE(br, nullptr);
  EXPECT_EQ(br->child_count(), 0u);
  dom::Element* img = dom::QuerySelector(*doc, "img");
  ASSERT_NE(img, nullptr);
  EXPECT_EQ(img->GetAttribute("src").value(), "x.png");
}

TEST(HtmlTest, RawTextScript)
{
  auto doc = ParseDoc("<script>var a = \"</p>\"; if (a < b) {}</script><p>after</p>");
  dom::Element* script = dom::QuerySelector(*doc, "script");
  ASSERT_NE(script, nullptr);
  EXPECT_EQ(script->TextContent(), "var a = \"</p>\"; if (a < b) {}");
  // No <p> was created inside the script.
  EXPECT_EQ(dom::QuerySelectorAll(*script, "p").size(), 0u);
  // The closing </script> was consumed correctly.
  dom::Element* p = dom::QuerySelector(*doc, "body p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "after");
}

TEST(HtmlTest, RawTextStyle)
{
  auto doc = ParseDoc("<style>p { color: red; }</style><p>x</p>");
  dom::Element* style = dom::QuerySelector(*doc, "style");
  ASSERT_NE(style, nullptr);
  EXPECT_EQ(style->TextContent(), "p { color: red; }");
}

TEST(HtmlTest, CharacterReferences)
{
  auto doc = ParseDoc("<p>&amp; &lt; &gt; &copy; &#65; &#x42; &nbsp;x</p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "& < > \xC2\xA9 A B \xC2\xA0x");
}

TEST(HtmlTest, NamedReferenceDoesNotSwallowFollowingText)
{
  // A named reference matches the *longest* prefix present in the table.  When
  // that match lacks its semicolon, the reference is still expanded and the
  // remainder is reconsumed as ordinary text (WHATWG 13.2.5.78: a
  // missing-semicolon-after-character-reference *parse error*, not a
  // rejection).  So "&ltx" is "<" followed by "x", and "&ampfoo;" is "&"
  // followed by "foo;".
  auto doc = ParseDoc("<p>&ampfoo; &ltx &notin; &apos;</p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "&foo; <x \xE2\x88\x89 '");
}

TEST(HtmlTest, FullEntityTableLookups)
{
  // Entities beyond the old common subset resolve against the full WHATWG
  // table: &rArr; (U+21D2), &Implies; (U+21D2), &hellip; (U+2026),
  // &NotEqualTilde; is a two-codepoint sequence (U+2242 U+0338).
  auto doc = ParseDoc("<p>&rArr; &Implies; &hellip; &NotEqualTilde;</p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "\xE2\x87\x92 \xE2\x87\x92 \xE2\x80\xA6 \xE2\x89\x82\xCC\xB8");
}

TEST(HtmlTest, LegacyNoSemicolonEntities)
{
  // A named reference without its trailing semicolon is a parse error but is
  // still expanded, in text as well as in attributes.  This used to be gated
  // on the legacy no-semicolon list *and* rejected whenever an alphanumeric
  // followed, which meant a missing semicolon silently disabled the entity in
  // most real markup.  The spec's own examples:
  //   "&notit; I tell you" -> "¬it; I tell you"
  //   "&copyx"             -> "©x"
  auto doc = ParseDoc("<p>&copy x &copyx &AElig &amp;x</p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  // &copy x -> ©x; &copyx -> ©x; &AElig -> Æ; &amp;x -> &x.
  EXPECT_EQ(p->TextContent(), "\xC2\xA9 x \xC2\xA9x \xC3\x86 &x");

  // The spec's two named examples.
  auto notit = ParseDoc("<p>&notit; I tell you</p>");
  EXPECT_EQ(dom::QuerySelector(*notit, "p")->TextContent(),
            "\xC2\xAC"
            "it; I tell you");
  auto crafts = ParseDoc("<p>Arts&ampcrafts</p>");
  EXPECT_EQ(dom::QuerySelector(*crafts, "p")->TextContent(), "Arts&crafts");
}

TEST(HtmlTest, MissingSemicolonAttributeReferenceIsLiteral)
{
  // The one case where a semicolon-less reference is *not* expanded: inside an
  // attribute, when the next character is '=' or an alphanumeric.  This is the
  // spec's "for historical reasons" rule, and it is attribute-scoped -- which is
  // the contrast with the text cases above.
  {
    auto doc = ParseDoc("<p><input value=\"Arts&ampcrafts\"></p>");
    dom::Element* input = dom::QuerySelector(*doc, "input");
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->GetAttribute("value"), "Arts&ampcrafts");
  }
  {
    auto doc = ParseDoc("<p><input value=\"&amp=x\"></p>");
    dom::Element* input = dom::QuerySelector(*doc, "input");
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->GetAttribute("value"), "&amp=x");
  }
  // Inside an attribute but *not* followed by '=' or an alnum, it expands.
  {
    auto doc = ParseDoc("<p><input value=\"&notin\"></p>");
    dom::Element* input = dom::QuerySelector(*doc, "input");
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->GetAttribute("value"), "\xE2\x88\x89");
  }
}

TEST(HtmlTest, RcdataRawtextEndTagClosesWithWhitespace)
{
  // A RCDATA/RAWTEXT end tag may be followed by whitespace or a slash before
  // '>' (attributes / self-closing); the element must still close instead of
  // swallowing the rest of the document as text.
  auto doc = ParseDoc("<textarea>a</textarea ><p>x</p>");
  dom::Element* ta = dom::QuerySelector(*doc, "textarea");
  ASSERT_NE(ta, nullptr);
  EXPECT_EQ(ta->TextContent(), "a");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "x");

  auto doc2 = ParseDoc("<style>a</style\n><p>x</p>");
  dom::Element* style = dom::QuerySelector(*doc2, "style");
  ASSERT_NE(style, nullptr);
  EXPECT_EQ(style->TextContent(), "a");
  dom::Element* p2 = dom::QuerySelector(*doc2, "p");
  ASSERT_NE(p2, nullptr);
  EXPECT_EQ(p2->TextContent(), "x");
}

TEST(HtmlTest, BeforeHeadEndTagDoesNotPopHtmlRoot)
{
  // In the "before head" insertion mode an end tag is a parse error and must
  // be ignored; popping the html root here would make body a sibling of html.
  auto doc = ParseDoc("<html></head><body>x</body></html>");
  dom::Element* html = doc->document_element();
  ASSERT_NE(html, nullptr);
  EXPECT_EQ(html->tag_name(), "html");
  EXPECT_EQ(html->child_count(), 2u); // head + body
  dom::Element* head = dom::QuerySelector(*doc, "head");
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->parent(), html);
  dom::Element* body = dom::QuerySelector(*doc, "body");
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->parent(), html);
  EXPECT_EQ(body->TextContent(), "x");
}

TEST(HtmlTest, SelfClosingSlashDoesNotCreateEmptyAttribute)
{
  // `<div />` must not produce an empty-named attribute (the '/' routes to
  // the after-attribute-name state, not a new attribute).
  auto doc = ParseDoc("<div />x");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->attributes().size(), 0u);

  // Attributes before the slash are preserved.
  auto doc2 = ParseDoc("<div a=\"b\"/>x");
  dom::Element* div2 = dom::QuerySelector(*doc2, "div");
  ASSERT_NE(div2, nullptr);
  ASSERT_EQ(div2->attributes().size(), 1u);
  EXPECT_EQ(div2->attributes()[0].name, "a");
  EXPECT_EQ(div2->attributes()[0].value, "b");
}

TEST(HtmlTest, Comments)
{
  auto doc = ParseDoc("<!-- hello --><p>x</p><!-- done -->");
  // A comment before <html> is attached to the Document.
  EXPECT_EQ(doc->child_count(), 2u); // comment + html
  EXPECT_EQ(doc->first_child()->node_type(), dom::NodeType::kComment);
  EXPECT_EQ(static_cast<dom::Comment*>(doc->first_child())->data(), " hello ");
  // A trailing comment inside <body> is attached to the body.
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->last_child()->node_type(), dom::NodeType::kComment);
}

TEST(HtmlTest, AttributesQuotingStyles)
{
  auto doc = ParseDoc("<div id=\"double\" class='single' data-z=unquoted></div>");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->GetAttribute("id").value(), "double");
  EXPECT_EQ(div->GetAttribute("class").value(), "single");
  EXPECT_EQ(div->GetAttribute("data-z").value(), "unquoted");
}

TEST(HtmlTest, UnorderedListItems)
{
  auto doc = ParseDoc("<ul><li>one<li>two</ul>");
  const auto items = dom::QuerySelectorAll(*doc, "li");
  ASSERT_EQ(items.size(), 2u);
  EXPECT_EQ(items[0]->TextContent(), "one");
  EXPECT_EQ(items[1]->TextContent(), "two");
}

// A <li> inside a nested <ul>/<ol> must not close an outer <li> (WHATWG
// 13.2.6.4.7: the li search stops at a special element other than
// address/div/p, and <ul>/<ol> are special).
TEST(HtmlTest, NestedListItemsDoNotCloseOuterLi)
{
  auto doc = ParseDoc("<ul><li>a<ul><li>x</li></ul></li><li>b</li></ul>");
  const auto lis = dom::QuerySelectorAll(*doc, "li");
  ASSERT_EQ(lis.size(), 3u);
  // li[0] contains the nested ul, li[1] is inside it, li[2] is the outer
  // second item.
  EXPECT_EQ(lis[0]->TextContent(), "ax");
  EXPECT_EQ(lis[1]->TextContent(), "x");
  EXPECT_EQ(lis[2]->TextContent(), "b");
  // The nested ul is a child of the first li, not a sibling.
  dom::Element* inner_ul = dom::QuerySelector(*lis[0], "ul");
  ASSERT_NE(inner_ul, nullptr);
  EXPECT_EQ(inner_ul->parent(), lis[0]);
  // Both the inner li and the outer second li share the outer ul ancestor.
  EXPECT_EQ(lis[1]->parent(), inner_ul);
  EXPECT_EQ(lis[2]->parent(), lis[0]->parent());
}

TEST(HtmlTest, HeadingsCloseEachOther)
{
  auto doc = ParseDoc("<h1>a<h2>b<h3>c");
  const auto h1 = dom::QuerySelectorAll(*doc, "h1");
  const auto h2 = dom::QuerySelectorAll(*doc, "h2");
  const auto h3 = dom::QuerySelectorAll(*doc, "h3");
  EXPECT_EQ(h1.size(), 1u);
  EXPECT_EQ(h2.size(), 1u);
  EXPECT_EQ(h3.size(), 1u);
}

TEST(HtmlTest, MalformedInput)
{
  auto doc = ParseDoc("<div><span>unclosed<div>other</div></span>");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_NE(dom::QuerySelector(*doc, "span"), nullptr);
  EXPECT_NE(dom::QuerySelector(*doc, "div div"), nullptr);
}

TEST(HtmlTest, StrayEndTagIgnored)
{
  auto doc = ParseDoc("</div><p>ok</p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "ok");
}

TEST(HtmlTest, NestedInlineElements)
{
  auto doc = ParseDoc("<p>a <em>b <strong>c</strong> d</em> e</p>");
  dom::Element* em = dom::QuerySelector(*doc, "em");
  ASSERT_NE(em, nullptr);
  dom::Element* strong = dom::QuerySelector(*doc, "strong");
  ASSERT_NE(strong, nullptr);
  EXPECT_EQ(strong->TextContent(), "c");
  EXPECT_EQ(dom::QuerySelector(*doc, "p")->TextContent(), "a b c d e");
}

TEST(HtmlTest, EmptyDocument)
{
  auto doc = ParseDoc("");
  EXPECT_NE(doc->document_element(), nullptr);
  EXPECT_EQ(doc->document_element()->tag_name(), "html");
}

TEST(HtmlTest, WhitespacePreserved)
{
  auto doc = ParseDoc("<p>  spaced  </p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "  spaced  ");
}

TEST(HtmlTest, AdoptionAgencyReconstructsFormatting)
{
  auto doc = ParseDoc("<b>1<i>2</b>3</i>");
  EXPECT_EQ(doc->ToString(), "<html><head></head><body><b>1<i>2</i></b><i>3</i></body></html>");
}

TEST(HtmlTest, AdoptionAgencyCanonical)
{
  auto doc = ParseDoc("<p>1<b>2<i>3</b>4</i>5</p>");
  EXPECT_EQ(doc->ToString(),
            "<html><head></head><body><p>1<b>2<i>3</i></b><i>4</i>5</p></body></html>");
}

TEST(HtmlTest, AdoptionAgencyWithFurthestBlock)
{
  // WHATWG 13.2.10.2: a special element (p) inside the formatting element.
  auto doc = ParseDoc("<b>1<p>2</b>3</p>");
  EXPECT_EQ(doc->ToString(), "<html><head></head><body><b>1</b><p><b>2</b>3</p></body></html>");
}

// Regression: the adoption agency inner loop used to re-index the current node
// after removing it from the stack, which returned -1 and dereferenced
// stack_[-2] (overflow) -- for inputs with a non-formatting element (e.g.
// <span>) between the formatting element and the furthest block this looped
// forever.  These all parsed to a well-formed tree instead of hanging.
TEST(HtmlTest, AdoptionAgencySpanBetweenFormattingAndBlock)
{
  auto doc = ParseDoc("<b><span>x<div>y</b>");
  EXPECT_EQ(doc->ToString(),
            "<html><head></head><body><b><span>x</span></b><div><b>y</b></div></body></html>");
}

TEST(HtmlTest, AdoptionAgencyEmSpanDiv)
{
  auto doc = ParseDoc("<em><span>a<div>b</em>");
  EXPECT_EQ(doc->ToString(),
            "<html><head></head><body><em><span>a</span></em><div><em>b</em></div></body></html>");
}

TEST(HtmlTest, AdoptionAgencyBoldDivParagraph)
{
  auto doc = ParseDoc("<b><div><p>x</b>");
  EXPECT_EQ(doc->ToString(),
            "<html><head></head><body><b></b><div><b><p>x</p></b></div></body></html>");
}

TEST(HtmlTest, NoahsArkBoundsFormattingElements)
{
  // Four nested <b> elements (same tag + attributes) trigger the Noah's Ark
  // clause; the DOM must still nest correctly.
  auto doc = ParseDoc("<b class=\"x\"><b><b class=\"x\"><b>y</b></b></b></b>");
  EXPECT_EQ(doc->ToString(),
            "<html><head></head><body><b class=\"x\"><b><b "
            "class=\"x\"><b>y</b></b></b></b></body></html>");
}

TEST(HtmlTest, ScriptDataEscapedComment)
{
  auto doc = ParseDoc("<script>a<!--b-->c</script><p>x</p>");
  dom::Element* script = dom::QuerySelector(*doc, "script");
  ASSERT_NE(script, nullptr);
  EXPECT_EQ(script->TextContent(), "a<!--b-->c");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "x");
}

TEST(HtmlTest, ScriptDataDoubleEscape)
{
  // A nested <script> inside an HTML-comment-like <!-- --> region must not
  // close the outer script; it enters the double-escaped state instead.
  auto doc = ParseDoc("<script><!--<script></script>--></script><p>x</p>");
  dom::Element* script = dom::QuerySelector(*doc, "script");
  ASSERT_NE(script, nullptr);
  EXPECT_EQ(script->TextContent(), "<!--<script></script>-->");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "x");
}

// Returns the nesting depth of the deepest element under |node|.
int MaxDepth(const dom::Node* node)
{
  int deepest = 1;
  for (dom::Node* child : node->ChildNodes()) {
    if (child->node_type() == dom::NodeType::kElement) {
      deepest = std::max(deepest, 1 + MaxDepth(child));
    }
  }
  return deepest;
}

TEST(HtmlTest, ShallowNestingIsPreserved)
{
  // Normal pages well under the depth cap must be kept intact.  The count
  // includes the implied html/body skeleton, so it exceeds 100.
  std::string html;
  for (int i = 0; i < 100; ++i)
    html += "<div>";
  for (int i = 0; i < 100; ++i)
    html += "</div>";
  auto doc = ParseDoc(html);
  EXPECT_GE(MaxDepth(doc.get()), 100);
}

TEST(HtmlTest, OverDeepNestingIsCapped)
{
  // Pathological nesting must not produce a DOM deep enough to overflow the
  // stack in the recursive style/layout walks; the parser drops the
  // over-deep subtree.
  std::string html;
  for (int i = 0; i < 10000; ++i)
    html += "<div>";
  for (int i = 0; i < 10000; ++i)
    html += "</div>";
  auto doc = ParseDoc(html);
  // The depth cap is internal; assert the result stays far below the input
  // nesting so the recursive downstream walks cannot overflow.
  EXPECT_LT(MaxDepth(doc.get()), 1000);
}

TEST(HtmlTest, DuplicateAttributesKeepTheFirstValue)
{
  // WHATWG 13.2.5.34: a duplicate attribute is a parse error and the *new*
  // attribute must be removed from the token, so the first occurrence wins.
  // The engine kept both and overwrote, making the last one win.  Beyond
  // conformance this is a parser-differential surface: HTML sanitizers read
  // the first occurrence while a naive allow-list filter often reads the last.
  {
    auto doc = ParseDoc("<body><div class=\"a\" class=\"b\">x</div></body>");
    const dom::Element* div = dom::QuerySelector(*doc, "div");
    ASSERT_NE(div, nullptr);
    EXPECT_EQ(div->GetAttribute("class"), "a");
    // Only one attribute is present, not two.
    std::size_t class_attrs = 0;
    for (const auto& attr : div->attributes()) {
      if (attr.name == "class") {
        ++class_attrs;
      }
    }
    EXPECT_EQ(class_attrs, 1u);
  }
  {
    auto doc = ParseDoc("<body><input type=\"text\" type=\"file\"></body>");
    const dom::Element* input = dom::QuerySelector(*doc, "input");
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(input->GetAttribute("type"), "text");
  }
  // Distinct attributes are unaffected.
  {
    auto doc = ParseDoc("<body><div class=\"a\" id=\"b\">x</div></body>");
    const dom::Element* div = dom::QuerySelector(*doc, "div");
    ASSERT_NE(div, nullptr);
    EXPECT_EQ(div->GetAttribute("class"), "a");
    EXPECT_EQ(div->GetAttribute("id"), "b");
  }
}

// ---- <noscript> / <noframes> / <template> in head (13.2.6.4.4) -----------

TEST(HtmlTest, NoscriptInHeadKeepsBodyUsable)
{
  // Regression: <noscript> in <head> used to be inserted as an ordinary
  // element without switching the tokenizer to RAWTEXT.  The insertion mode
  // therefore stayed at "in head" with <noscript> on the stack of open
  // elements, so the first start tag *inside* <noscript> hit the "in head"
  // "anything else" rule, whose PopElement() popped <noscript> rather than
  // <head>.  From there the mode stack and the stack of open elements stayed
  // desynchronised for the rest of the document: <body> was inserted as a
  // child of <head> and every following element became a direct child of
  // <html>, which left `document.body` null for the whole page.
  auto doc = ParseDoc("<!DOCTYPE html><html><head>"
                      "<noscript><div id=ns>N</div></noscript>"
                      "</head><body><div id=c>x</div></body></html>");
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr) << "document.body must exist and be a real <body>";
  // <body> must be a child of <html>, not of <head>.
  EXPECT_EQ(ParentTag(body), "html");
  EXPECT_EQ(dom::QuerySelector(*doc, "#c"), body->first_child());
  // The <div> inside <noscript> is text, not a live element.
  dom::Element* noscript = dom::QuerySelector(*doc, "noscript");
  ASSERT_NE(noscript, nullptr);
  // Only a text node, no element children.
  ASSERT_EQ(noscript->child_count(), 1u);
  EXPECT_EQ(noscript->first_child()->node_type(), dom::NodeType::kText);
  EXPECT_EQ(noscript->TextContent(), "<div id=ns>N</div>");
}

TEST(HtmlTest, EmptyNoscriptInHeadKeepsBodyUsable)
{
  auto doc = ParseDoc("<!DOCTYPE html><html><head><noscript></noscript></head>"
                      "<body><p>x</p></body></html>");
  ASSERT_NE(Body(*doc), nullptr);
  EXPECT_NE(dom::QuerySelector(*doc, "p"), nullptr);
}

TEST(HtmlTest, TemplateInHeadDoesNotCorruptTheTree)
{
  // Regression guard: <template> in head must not desynchronise the parser the
  // way <noscript> once did.  The content is parsed with the "in template"
  // insertion mode (13.2.6.4.18) and routed into the template contents
  // fragment (13.2.5.3); after </template> the parser returns to "in head".
  auto doc = ParseDoc("<!DOCTYPE html><html><head>"
                      "<template><div>TT</div></template>"
                      "</head><body><p>x</p></body></html>");
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(ParentTag(body), "html");
  EXPECT_NE(dom::QuerySelector(*doc, "p"), nullptr);
}

TEST(HtmlTest, TemplateChildrenGoIntoTheContentsFragment)
{
  // WHATWG HTML 13.2.5.3: when the adjusted insertion location is inside a
  // <template> element, nodes are inserted into the template contents instead
  // of the element itself.  template.content is what Vue's runtime DOM reads
  // (createElement + innerHTML + content.firstChild); parsed markup must
  // populate the same fragment.
  auto doc = ParseDoc("<!DOCTYPE html><html><body>"
                      "<template id=card><div class=face>TT</div>"
                      "<span>extra</span></template>"
                      "<p id=after>done</p></body></html>");
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  dom::Element* template_el = dom::QuerySelector(*doc, "#card");
  ASSERT_NE(template_el, nullptr);
  dom::HTMLTemplateElement* tpl = template_el->AsTemplate();
  ASSERT_NE(tpl, nullptr) << "parsed <template> must be an HTMLTemplateElement";
  // The element itself has no children; they live in the contents fragment.
  EXPECT_EQ(template_el->first_child(), nullptr);
  ASSERT_NE(tpl->content(), nullptr);
  dom::Node* first = tpl->content()->first_child();
  ASSERT_NE(first, nullptr);
  ASSERT_EQ(first->node_type(), dom::NodeType::kElement);
  EXPECT_EQ(static_cast<dom::Element*>(first)->tag_name(), "div");
  EXPECT_EQ(static_cast<dom::Element*>(first)->GetAttribute("class").value_or(""), "face");
  EXPECT_EQ(tpl->content()->child_count(), 2u);
  // Follow-up content stays outside the template.
  dom::Element* after = dom::QuerySelector(*doc, "#after");
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(after->parent(), body);
  // Serialization includes the contents (browser outerHTML behavior).
  const std::string html = template_el->ToString();
  EXPECT_NE(html.find("<div class=\"face\">TT</div>"), std::string::npos) << html;
}

// ---- "in template" insertion mode (13.2.6.4.18) --------------------------

TEST(HtmlTest, TemplateInHeadParsesMarkupIntoContents)
{
  // A <template> in head now runs the real "in template" insertion mode, so
  // its children are parsed as markup (previously the element was switched to
  // RAWTEXT and the content stayed text).  They land in template.content.
  auto doc = ParseDoc("<!DOCTYPE html><html><head>"
                      "<template id=t><div>TT</div></template>"
                      "</head><body><p>x</p></body></html>");
  dom::Element* template_el = dom::QuerySelector(*doc, "#t");
  ASSERT_NE(template_el, nullptr);
  dom::HTMLTemplateElement* tpl = template_el->AsTemplate();
  ASSERT_NE(tpl, nullptr);
  EXPECT_EQ(template_el->first_child(), nullptr);
  dom::Element* div = dom::QuerySelector(*tpl->content(), "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->TextContent(), "TT");
  // The template itself is a child of head and the parser stayed in sync.
  EXPECT_EQ(ParentTag(template_el), "head");
  ASSERT_NE(Body(*doc), nullptr);
  EXPECT_EQ(ParentTag(Body(*doc)), "html");
}

TEST(HtmlTest, TemplateRoutesTableContentOutsideATable)
{
  // "in template" routes a <tr> to "in table body" (and then <td> to
  // "in row"/"in cell") even though there is no <table>: the row is inserted
  // directly into the template contents, with no implicit <tbody>.
  auto doc = ParseDoc("<body><template id=t><tr><td>x</td></tr></template>"
                      "<p id=after>y</p></body>");
  dom::Element* template_el = dom::QuerySelector(*doc, "#t");
  ASSERT_NE(template_el, nullptr);
  dom::HTMLTemplateElement* tpl = template_el->AsTemplate();
  ASSERT_NE(tpl, nullptr);
  dom::Element* tr = dom::QuerySelector(*tpl->content(), "tr");
  ASSERT_NE(tr, nullptr);
  dom::Element* td = dom::QuerySelector(*tr, "td");
  ASSERT_NE(td, nullptr);
  EXPECT_EQ(td->TextContent(), "x");
  EXPECT_EQ(dom::QuerySelectorAll(*tpl->content(), "tbody").size(), 0u);
  // Content after </template> returns to the parent (body).
  dom::Element* after = dom::QuerySelector(*doc, "#after");
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(after->parent(), Body(*doc));
  EXPECT_EQ(template_el->parent(), Body(*doc));
}

TEST(HtmlTest, TemplateInsideTableRoutesRowsIntoContents)
{
  // A <template> in table content is processed with the in head rules (it is a
  // child of the table), and its own content starts in "in template": the
  // <tr>/<td> are routed by the template rules, not fostered out of the table.
  auto doc = ParseDoc("<table id=table><template id=tpl>"
                      "<tr><td>x</td></tr></template></table>");
  dom::Element* table = dom::QuerySelector(*doc, "#table");
  ASSERT_NE(table, nullptr);
  dom::Element* template_el = dom::QuerySelector(*doc, "#tpl");
  ASSERT_NE(template_el, nullptr);
  EXPECT_EQ(template_el->parent(), table);
  dom::HTMLTemplateElement* tpl = template_el->AsTemplate();
  ASSERT_NE(tpl, nullptr);
  dom::Element* td = dom::QuerySelector(*tpl->content(), "td");
  ASSERT_NE(td, nullptr);
  EXPECT_EQ(td->TextContent(), "x");
  EXPECT_EQ(dom::QuerySelectorAll(*tpl->content(), "tbody").size(), 0u);
}

TEST(HtmlTest, TemplateEndTagRestoresParentContent)
{
  // </template> closes the template (marker cleared, template insertion mode
  // popped, insertion mode reset); subsequent content goes to the parent.
  auto doc = ParseDoc("<div id=d><template><span id=in>in</span></template>"
                      "<span id=out>out</span></div>");
  dom::Element* div = dom::QuerySelector(*doc, "#d");
  ASSERT_NE(div, nullptr);
  dom::Element* template_el = dom::QuerySelector(*div, "template");
  ASSERT_NE(template_el, nullptr);
  dom::HTMLTemplateElement* tpl = template_el->AsTemplate();
  ASSERT_NE(tpl, nullptr);
  dom::Element* in = dom::QuerySelector(*tpl->content(), "#in");
  ASSERT_NE(in, nullptr);
  EXPECT_EQ(in->TextContent(), "in");
  dom::Element* out = dom::QuerySelector(*doc, "#out");
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out->parent(), div);
  EXPECT_EQ(out->TextContent(), "out");
}

TEST(HtmlTest, StrayTemplateEndTagIsIgnored)
{
  auto doc = ParseDoc("<div id=d>a</template>b</div>");
  dom::Element* div = dom::QuerySelector(*doc, "#d");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->TextContent(), "ab");
}

TEST(HtmlTest, TemplateAtEofIsClosed)
{
  // EOF while "in template": the element is popped, the marker cleared and the
  // template insertion mode stack emptied, leaving a usable body.
  auto doc = ParseDoc("<body><template id=t><div>x");
  ASSERT_NE(Body(*doc), nullptr);
  dom::Element* template_el = dom::QuerySelector(*doc, "#t");
  ASSERT_NE(template_el, nullptr);
  dom::HTMLTemplateElement* tpl = template_el->AsTemplate();
  ASSERT_NE(tpl, nullptr);
  dom::Element* div = dom::QuerySelector(*tpl->content(), "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->TextContent(), "x");
}

// ---- form element pointer (13.2.1, 13.2.6.4.7) ---------------------------

TEST(HtmlTest, NestedFormStartTagIsIgnored)
{
  // The second <form> is a parse error and is ignored while the form element
  // pointer is set; </form> then closes the first form.
  auto doc = ParseDoc("<form id=a><form id=b></form><p id=after>x</p>");
  const auto forms = dom::QuerySelectorAll(*doc, "form");
  ASSERT_EQ(forms.size(), 1u);
  EXPECT_EQ(forms[0]->GetAttribute("id").value_or(""), "a");
  EXPECT_EQ(dom::QuerySelector(*doc, "#b"), nullptr);
  // </form> removed the form from the stack of open elements, so the paragraph
  // is a child of body rather than of the form.
  dom::Element* after = dom::QuerySelector(*doc, "#after");
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(after->parent(), Body(*doc));
}

TEST(HtmlTest, SiblingFormsParseIndependently)
{
  // The form element pointer is cleared by each </form>, so a following
  // sibling <form> must not be ignored.
  auto doc = ParseDoc("<form id=a></form><form id=b></form><p id=after>x</p>");
  dom::Element* a = dom::QuerySelector(*doc, "#a");
  dom::Element* b = dom::QuerySelector(*doc, "#b");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(a->parent(), Body(*doc));
  EXPECT_EQ(b->parent(), Body(*doc));
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "form").size(), 2u);
  dom::Element* after = dom::QuerySelector(*doc, "#after");
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(after->parent(), Body(*doc));
}

TEST(HtmlTest, FormInsideTemplateDoesNotSetFormPointer)
{
  // A <form> inside <template> is inserted into the template contents but does
  // not set the form element pointer, so the following outer <form> is neither
  // ignored nor nested inside the template's form.
  auto doc = ParseDoc("<body><template id=t><form id=inner></form></template>"
                      "<form id=outer></form></body>");
  dom::Element* template_el = dom::QuerySelector(*doc, "#t");
  ASSERT_NE(template_el, nullptr);
  dom::HTMLTemplateElement* tpl = template_el->AsTemplate();
  ASSERT_NE(tpl, nullptr);
  dom::Element* inner = dom::QuerySelector(*tpl->content(), "#inner");
  ASSERT_NE(inner, nullptr);
  dom::Element* outer = dom::QuerySelector(*doc, "#outer");
  ASSERT_NE(outer, nullptr);
  EXPECT_EQ(outer->parent(), Body(*doc));
  EXPECT_EQ(ParentTag(outer), "body");
  // The outer form is not inside the template.
  EXPECT_EQ(dom::QuerySelector(*tpl->content(), "#outer"), nullptr);
}

TEST(HtmlTest, NoframesInHeadDoesNotCorruptTheTree)
{
  auto doc = ParseDoc("<!DOCTYPE html><html><head>"
                      "<noframes><div>N</div></noframes>"
                      "</head><body><p>x</p></body></html>");
  ASSERT_NE(Body(*doc), nullptr);
  EXPECT_NE(dom::QuerySelector(*doc, "p"), nullptr);
}

// ---- Newline normalization (13.2.3.5) ------------------------------------

TEST(HtmlTest, CarriageReturnsNormalizedToLf)
{
  // CRLF and bare CR are both normalized to LF before tokenization; newlines
  // in the DOM are always U+000A.
  auto doc = ParseDoc("<p>a\r\nb\rc</p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "a\nb\nc");

  // Inside attributes too.
  auto doc2 = ParseDoc("<div title=\"x\r\ny\"></div>");
  dom::Element* div = dom::QuerySelector(*doc2, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->GetAttribute("title").value(), "x\ny");
}

// ---- EOF in tag (eof-in-tag) ---------------------------------------------

TEST(HtmlTest, UnclosedTagAtEofIsDropped)
{
  // An unterminated <div at EOF is ignored entirely (eof-in-tag), not emitted
  // as a div element.
  auto doc = ParseDoc("<p>a<div");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "div").size(), 0u);
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "a");

  // Unquoted attribute value at EOF: tag dropped, value not created.
  auto doc2 = ParseDoc("<div a=");
  EXPECT_EQ(dom::QuerySelectorAll(*doc2, "div").size(), 0u);
}

// ---- Character references in unquoted attribute values --------------------

TEST(HtmlTest, CharacterReferenceInUnquotedAttribute)
{
  // A '&' in an unquoted attribute value starts a character reference
  // (13.2.5.38).
  auto doc = ParseDoc("<div href=a&amp;b></div>");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->GetAttribute("href").value(), "a&b");

  auto doc2 = ParseDoc("<div href=a&#65;b></div>");
  dom::Element* div2 = dom::QuerySelector(*doc2, "div");
  ASSERT_NE(div2, nullptr);
  EXPECT_EQ(div2->GetAttribute("href").value(), "aAb");
}

// A legacy no-semicolon named reference followed by '=' inside an attribute
// is emitted literally (13.2.5.78 "for historical reasons").
TEST(HtmlTest, LegacyReferenceBeforeEqualsInAttributeIsLiteral)
{
  auto doc = ParseDoc("<div title=\"&copy=x\"></div>");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->GetAttribute("title").value(), "&copy=x");

  // In text content the same sequence is resolved (©=x).
  auto doc2 = ParseDoc("<p>&copy=x</p>");
  dom::Element* p = dom::QuerySelector(*doc2, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "\xC2\xA9=x");
}

// ---- DOCTYPE public/system identifiers ------------------------------------

TEST(HtmlTest, DoctypePublicSystemIdentifiers)
{
  // A doctype with PUBLIC/SYSTEM identifiers must not confuse the parser;
  // the skeleton is still built and the body follows.
  auto doc = ParseDoc("<!DOCTYPE html PUBLIC \"-//W3C//DTD HTML 4.01//EN\" "
                      "\"http://www.w3.org/TR/html4/strict.dtd\"><p>x</p>");
  dom::Element* html = doc->document_element();
  ASSERT_NE(html, nullptr);
  EXPECT_EQ(html->tag_name(), "html");
  EXPECT_EQ(html->child_count(), 2u); // head + body
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "x");

  auto doc2 = ParseDoc("<!DOCTYPE html SYSTEM \"about:legacy-compat\"><p>y</p>");
  dom::Element* p2 = dom::QuerySelector(*doc2, "p");
  ASSERT_NE(p2, nullptr);
  EXPECT_EQ(p2->TextContent(), "y");

  // Single-quoted identifiers.
  auto doc3 = ParseDoc("<!DOCTYPE html PUBLIC '-//W3C//DTD XHTML 1.0//EN'>z");
  dom::Element* body = dom::QuerySelector(*doc3, "body");
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->TextContent(), "z");
}

// A stray doctype after the head is a parse error and is ignored, not reset
// back to "before html" (which would create a second html element).
TEST(HtmlTest, StrayDoctypeIsIgnored)
{
  auto doc = ParseDoc("<html><head></head><body>x<!DOCTYPE html>y</body></html>");
  dom::Element* html = doc->document_element();
  ASSERT_NE(html, nullptr);
  EXPECT_EQ(html->tag_name(), "html");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "html").size(), 1u);
  dom::Element* body = dom::QuerySelector(*doc, "body");
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->TextContent(), "xy");
}

// ---- PLAINTEXT element ----------------------------------------------------

TEST(HtmlTest, PlaintextElementConsumesRest)
{
  auto doc = ParseDoc("<p>before<plaintext>rest <div> not a tag</plaintext>after");
  dom::Element* plaintext = dom::QuerySelector(*doc, "plaintext");
  ASSERT_NE(plaintext, nullptr);
  EXPECT_EQ(plaintext->TextContent(), "rest <div> not a tag</plaintext>after");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "div").size(), 0u);
}

// ---- Raw text elements (xmp, iframe, noembed) -----------------------------

TEST(HtmlTest, RawTextXmpIframeNoembed)
{
  auto doc = ParseDoc("<xmp><p>raw</xmp><p>after</p>");
  dom::Element* xmp = dom::QuerySelector(*doc, "xmp");
  ASSERT_NE(xmp, nullptr);
  EXPECT_EQ(xmp->TextContent(), "<p>raw");
  dom::Element* p = dom::QuerySelector(*doc, "body p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "after");

  auto doc2 = ParseDoc("<iframe><div>hi</iframe><p>x</p>");
  dom::Element* iframe = dom::QuerySelector(*doc2, "iframe");
  ASSERT_NE(iframe, nullptr);
  EXPECT_EQ(iframe->TextContent(), "<div>hi");
  EXPECT_EQ(dom::QuerySelectorAll(*doc2, "div").size(), 0u);

  auto doc3 = ParseDoc("<noembed><b>raw</noembed><p>y</p>");
  dom::Element* noembed = dom::QuerySelector(*doc3, "noembed");
  ASSERT_NE(noembed, nullptr);
  EXPECT_EQ(noembed->TextContent(), "<b>raw");
  EXPECT_EQ(dom::QuerySelectorAll(*doc3, "b").size(), 0u);
}

// ---- hr / center / dd / dt close a p --------------------------------------

TEST(HtmlTest, HrCenterCloseOpenP)
{
  // <hr> and <center> close an open <p> (13.2.6.4.7).
  auto doc = ParseDoc("<p>a<hr>b");
  const auto ps = dom::QuerySelectorAll(*doc, "p");
  ASSERT_EQ(ps.size(), 1u);
  EXPECT_EQ(ps[0]->TextContent(), "a");
  dom::Element* hr = dom::QuerySelector(*doc, "hr");
  ASSERT_NE(hr, nullptr);
  EXPECT_EQ(hr->parent(), dom::QuerySelector(*doc, "body"));

  auto doc2 = ParseDoc("<p>a<center>b");
  const auto ps2 = dom::QuerySelectorAll(*doc2, "p");
  ASSERT_EQ(ps2.size(), 1u);
  EXPECT_EQ(ps2[0]->TextContent(), "a");
  dom::Element* center = dom::QuerySelector(*doc2, "center");
  ASSERT_NE(center, nullptr);
  EXPECT_EQ(center->parent(), dom::QuerySelector(*doc2, "body"));
}

TEST(HtmlTest, DdDtCloseEachOther)
{
  auto doc = ParseDoc("<dl><dt>a<dd>b<dt>c</dl>");
  const auto dts = dom::QuerySelectorAll(*doc, "dt");
  const auto dds = dom::QuerySelectorAll(*doc, "dd");
  ASSERT_EQ(dts.size(), 2u);
  ASSERT_EQ(dds.size(), 1u);
  EXPECT_EQ(dts[0]->TextContent(), "a");
  EXPECT_EQ(dds[0]->TextContent(), "b");
  EXPECT_EQ(dts[1]->TextContent(), "c");
  // dd is a sibling of both dt elements (all under dl).
  dom::Element* dl = dom::QuerySelector(*doc, "dl");
  ASSERT_NE(dl, nullptr);
  EXPECT_EQ(dl->child_count(), 3u);
}

// A name-value group may have several dd elements (one dt, many values) and
// several dt elements (many names, one or more dd values) -- WHATWG 4.4.9.
TEST(HtmlTest, DlMultipleDtAndDd)
{
  auto doc = ParseDoc("<dl><dt>Authors<dd>John<dd>Luke<dt>Editor<dd>Frank</dl>");
  const auto dts = dom::QuerySelectorAll(*doc, "dt");
  const auto dds = dom::QuerySelectorAll(*doc, "dd");
  ASSERT_EQ(dts.size(), 2u);
  ASSERT_EQ(dds.size(), 3u);
  EXPECT_EQ(dts[0]->TextContent(), "Authors");
  EXPECT_EQ(dds[0]->TextContent(), "John");
  EXPECT_EQ(dds[1]->TextContent(), "Luke");
  EXPECT_EQ(dts[1]->TextContent(), "Editor");
  EXPECT_EQ(dds[2]->TextContent(), "Frank");
  dom::Element* dl = dom::QuerySelector(*doc, "dl");
  ASSERT_NE(dl, nullptr);
  EXPECT_EQ(dl->child_count(), 5u); // dt, dd, dd, dt, dd -- all siblings
}

// A dl may wrap name-value groups in div elements (WHATWG 4.4.9 content model
// second form); the dt/dd inside a div child still nest under the dl.
TEST(HtmlTest, DlGroupsWrappedInDiv)
{
  auto doc = ParseDoc("<dl><div><dt>Time<dd>2004</div>"
                      "<div><dt>Author<dt>Editor<dd>Bob<dd>Ann</div></dl>");
  const auto divs = dom::QuerySelectorAll(*doc, "dl > div");
  ASSERT_EQ(divs.size(), 2u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "dt").size(), 3u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "dd").size(), 3u);
  // The first div holds one dt + one dd.
  EXPECT_EQ(divs[0]->child_count(), 2u);
  // The second div holds two dt + two dd.
  EXPECT_EQ(divs[1]->child_count(), 4u);
}

// ---- after-head content goes into head ------------------------------------

TEST(HtmlTest, AfterHeadElementsGoIntoHead)
{
  // base/link/meta/style/script after </head> are still processed with the
  // "in head" rules and end up in the head element (13.2.6.4.6).
  auto doc = ParseDoc("<head></head><link rel=\"stylesheet\" href=\"a.css\">"
                      "<meta charset=\"utf-8\"><body>x</body>");
  dom::Element* head = dom::QuerySelector(*doc, "head");
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(dom::QuerySelectorAll(*head, "link").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*head, "meta").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "body link").size(), 0u);
}

// ---- Self-closing flag on non-void elements is ignored --------------------

TEST(HtmlTest, SelfClosingOnNonVoidElementIsIgnored)
{
  // <div/> is a parse error; the element stays open (no self-closing pop).
  auto doc = ParseDoc("<div/>x");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->TextContent(), "x");
}

// ---- Tables ---------------------------------------------------------------

TEST(HtmlTest, TableStructure)
{
  auto doc = ParseDoc("<table><caption>Cap</caption>"
                      "<tr><td>A</td><td>B</td></tr>"
                      "<tr><td>C</td></tr></table>");
  dom::Element* table = dom::QuerySelector(*doc, "table");
  ASSERT_NE(table, nullptr);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "caption").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tbody").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tr").size(), 2u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "td").size(), 3u);
  EXPECT_EQ(table->TextContent(), "CapABC");
}

TEST(HtmlTest, ReturnsToCellAfterScriptRawTextAndRcdata)
{
  for (const std::string tag : {"script", "style", "textarea", "title"}) {
    SCOPED_TRACE(tag);
    const auto doc = ParseDoc("<table><tr><td>one</td><td><span><" + tag + ">a < b</" + tag +
                              "></span></td><td><a href='/more'>more</a></td></tr>"
                              "<tr><th>next</th></tr></table><p>after</p>");
    const auto cells = dom::QuerySelectorAll(*doc, "tr > td");
    ASSERT_EQ(cells.size(), 3u);
    EXPECT_EQ(cells[1]->TextContent(), "a < b");
    EXPECT_EQ(cells[2]->TextContent(), "more");
    EXPECT_NE(dom::QuerySelector(*doc, "td > a"), nullptr);
    EXPECT_NE(dom::QuerySelector(*doc, "tr > th"), nullptr);
    EXPECT_NE(dom::QuerySelector(*doc, "body > p"), nullptr);
  }
}

TEST(HtmlTest, CaptionRestoresTableModeAfterTextElement)
{
  const auto doc = ParseDoc("<table><caption><style>b{color:red}</style>Caption</caption>"
                            "<tr><td>cell</td></tr></table>");
  const auto* cell = dom::QuerySelector(*doc, "table > tbody > tr > td");
  ASSERT_NE(cell, nullptr);
  EXPECT_EQ(cell->TextContent(), "cell");
}

TEST(HtmlTest, TableWithTheadTbodyTfoot)
{
  auto doc = ParseDoc("<table><thead><tr><th>H</th></tr></thead>"
                      "<tbody><tr><td>D</td></tr></tbody>"
                      "<tfoot><tr><td>F</td></tr></tfoot></table>");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "thead").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tbody").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tfoot").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "th").size(), 1u);
}

TEST(HtmlTest, TableColgroup)
{
  auto doc = ParseDoc("<table><colgroup><col><col></colgroup>"
                      "<tr><td>a</td><td>b</td></tr></table>");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "colgroup").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "col").size(), 2u);
  dom::Element* colgroup = dom::QuerySelector(*doc, "colgroup");
  ASSERT_NE(colgroup, nullptr);
  EXPECT_EQ(colgroup->child_count(), 2u);
}

TEST(HtmlTest, FosterParentingTextBeforeTable)
{
  // Text directly inside a table (not in a cell) is foster-parented to before
  // the table (13.2.6.4.10).
  auto doc = ParseDoc("<div>a<table>text<tr><td>c</td></tr></table>");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  dom::Element* table = dom::QuerySelector(*doc, "table");
  ASSERT_NE(table, nullptr);
  // The fostered text is a sibling of the table, before it, inside the div.
  EXPECT_EQ(table->parent(), div);
  dom::Node* before = nullptr;
  for (dom::Node* child : div->ChildNodes()) {
    if (child == table) {
      break;
    }
    before = child;
  }
  ASSERT_NE(before, nullptr);
  EXPECT_EQ(before->node_type(), dom::NodeType::kText);
  EXPECT_EQ(before->TextContent(), "atext");
  EXPECT_EQ(div->TextContent(), "atextc");
}

TEST(HtmlTest, FosterParentingMisnestedElement)
{
  // A block element inside a table is foster-parented out.
  auto doc = ParseDoc("<table><div>hello</div><tr><td>c</td></tr></table>");
  dom::Element* body = dom::QuerySelector(*doc, "body");
  ASSERT_NE(body, nullptr);
  dom::Element* div = dom::QuerySelector(*body, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->parent(), body);
  EXPECT_EQ(div->TextContent(), "hello");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "table div").size(), 0u);
}

TEST(HtmlTest, TableWhitespaceStaysInRow)
{
  // Whitespace inside table structure is preserved in place; it must not
  // create extra implicit tbody elements.
  auto doc = ParseDoc("<table>\n  <tr>\n    <td>x</td>\n  </tr>\n</table>");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tbody").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tr").size(), 1u);
}

TEST(HtmlTest, NestedTableInsideCell)
{
  auto doc = ParseDoc("<table><tr><td>a<table><tr><td>b</td></tr></table>c</td></tr></table>");
  // The inner table is nested inside the outer td, not a sibling.
  dom::Element* inner = dom::QuerySelector(*doc, "table table");
  ASSERT_NE(inner, nullptr);
  EXPECT_EQ(inner->parent(), dom::QuerySelector(*doc, "td"));
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "table").size(), 2u);
  dom::Element* outer = dom::QuerySelector(*doc, "table");
  ASSERT_NE(outer, nullptr);
  EXPECT_EQ(dom::QuerySelectorAll(*outer, "td").size(), 2u);
}

TEST(HtmlTest, CloseTableCellStartsNewRow)
{
  // Two consecutive cells: the first cell is closed by the second td.
  auto doc = ParseDoc("<table><tr><td>a<td>b</tr></table>");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tr").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "td").size(), 2u);
  dom::Element* tr = dom::QuerySelector(*doc, "tr");
  ASSERT_NE(tr, nullptr);
  EXPECT_EQ(tr->child_count(), 2u);
}

TEST(HtmlTest, ImplicitTbodyForBareRows)
{
  // A bare <tr> (or <td>) is wrapped in an implicit tbody.
  auto doc = ParseDoc("<table><tr><td>a</td></tr></table>");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "tbody").size(), 1u);
  dom::Element* tbody = dom::QuerySelector(*doc, "tbody");
  ASSERT_NE(tbody, nullptr);
  EXPECT_EQ(tbody->parent(), dom::QuerySelector(*doc, "table"));
}

// ---- doctype quirks flag is consumed (via tokenizer) -----------------------

TEST(HtmlTest, DoctypeQuirksConsumedWithoutBreakingParse)
{
  auto doc = ParseDoc("<!DOCTYPE html PUBLIC \"x\" \"y\"><p>z</p>");
  dom::Element* p = dom::QuerySelector(*doc, "p");
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->TextContent(), "z");
}

// WHATWG 13.2.6.4.4 "in head": a <noscript> start tag (scripting disabled)
// is inserted as a normal element; it must not pop <head> and create an
// implied <body>.  Baidu (and many other sites) put <noscript><meta
// http-equiv=refresh></noscript> in <head>; treating it as "anything else"
// discarded the subsequent real <body class=...> attributes and broke
// class-driven homepage CSS.
TEST(HtmlTest, NoscriptInHeadDoesNotCreateImpliedBody)
{
  auto doc =
      ParseDoc("<!DOCTYPE html><html><head><title>t</title>"
               "<noscript><meta http-equiv=\"refresh\" content=\"0;url=/\"></noscript>"
               "</head><body class=\"pc-home-index\"><div id=\"form\">x</div></body></html>");
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->GetAttribute("class").value_or(""), "pc-home-index");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "body").size(), 1u);
  dom::Element* noscript = dom::QuerySelector(*doc, "noscript");
  ASSERT_NE(noscript, nullptr);
  EXPECT_EQ(static_cast<dom::Element*>(noscript->parent())->tag_name(), "head");
  EXPECT_NE(dom::QuerySelector(*doc, "#form"), nullptr);
}

TEST(HtmlTest, UnclosedFormattingInCellDoesNotLeakPastTable)
{
  // Regression: an unclosed <b> inside a table cell must be closed when the
  // cell closes, not leak past the table and swallow following content.
  auto doc = ParseDoc("<!DOCTYPE html><html><head></head><body>\n"
                      "<table><tr><td>x<b><b>y</b> z<br>\n"
                      "<div>inner</div>\n"
                      "</td></tr></table>\n"
                      "<div>footer</div>\n"
                      "</body></html>");
  dom::Element* body = dom::QuerySelector(*doc, "body");
  ASSERT_NE(body, nullptr);
  const std::vector<dom::Element*> divs = dom::QuerySelectorAll(*doc, "div");
  ASSERT_GE(divs.size(), 2u);
  dom::Element* footer = divs.back();
  EXPECT_EQ(footer->TextContent(), "footer");
  // The footer must be a direct child of <body>, not nested inside a leaked <b>.
  ASSERT_NE(footer->parent(), nullptr);
  ASSERT_EQ(footer->parent()->node_type(), dom::NodeType::kElement);
  EXPECT_EQ(static_cast<dom::Element*>(footer->parent())->tag_name(), "body");
}

// ---------------------------------------------------------------------------
// "in select" / "in select in table" (WHATWG 13.2.6.4.16 / 13.2.6.4.17).
// Before these modes existed, options nested inside options and
// select-closing tokens (input/textarea/select-nested) stayed inside the
// select, so form widgets after a select were swallowed by it.
// ---------------------------------------------------------------------------

TEST(HtmlTest, OptionsBecomeSiblings)
{
  auto doc = ParseDoc("<body><select><option>a<option>b</select>");
  dom::Element* select = dom::QuerySelector(*doc, "select");
  ASSERT_NE(select, nullptr);
  const std::vector<dom::Element*> options = dom::QuerySelectorAll(*doc, "option");
  ASSERT_EQ(options.size(), 2u);
  EXPECT_EQ(options[0]->TextContent(), "a");
  EXPECT_EQ(options[1]->TextContent(), "b");
  EXPECT_EQ(options[0]->parent(), select);
  EXPECT_EQ(options[1]->parent(), select);
  EXPECT_EQ(select->child_count(), 2u);
}

TEST(HtmlTest, OptgroupClosesOptionAndPreviousOptgroup)
{
  auto doc =
      ParseDoc("<body><select><optgroup label=a><option>1<optgroup label=b><option>2</select>");
  const std::vector<dom::Element*> optgroups = dom::QuerySelectorAll(*doc, "optgroup");
  ASSERT_EQ(optgroups.size(), 2u);
  const std::vector<dom::Element*> options = dom::QuerySelectorAll(*doc, "option");
  ASSERT_EQ(options.size(), 2u);
  EXPECT_EQ(options[0]->parent(), optgroups[0]);
  EXPECT_EQ(options[1]->parent(), optgroups[1]);
  EXPECT_EQ(static_cast<dom::Element*>(optgroups[0]->parent())->tag_name(), "select");
  EXPECT_EQ(static_cast<dom::Element*>(optgroups[1]->parent())->tag_name(), "select");
}

TEST(HtmlTest, EndOptgroupPopsOptionThenOptgroup)
{
  auto doc = ParseDoc("<body><select><optgroup><option>x</optgroup><option>y</select>");
  const std::vector<dom::Element*> optgroups = dom::QuerySelectorAll(*doc, "optgroup");
  ASSERT_EQ(optgroups.size(), 1u);
  const std::vector<dom::Element*> options = dom::QuerySelectorAll(*doc, "option");
  ASSERT_EQ(options.size(), 2u);
  EXPECT_EQ(options[0]->parent(), optgroups[0]);
  EXPECT_EQ(static_cast<dom::Element*>(options[1]->parent())->tag_name(), "select");
}

TEST(HtmlTest, InputAbortsSelect)
{
  auto doc = ParseDoc("<body><select><option>a<input value=v></select>");
  dom::Element* select = dom::QuerySelector(*doc, "select");
  ASSERT_NE(select, nullptr);
  const std::vector<dom::Element*> inputs = dom::QuerySelectorAll(*doc, "input");
  ASSERT_EQ(inputs.size(), 1u);
  // The input is a sibling of the select, not a child: the select was closed
  // and the trailing </select> was ignored (no select in scope anymore).
  EXPECT_EQ(static_cast<dom::Element*>(inputs[0]->parent())->tag_name(), "body");
  EXPECT_EQ(select->TextContent(), "a");
}

TEST(HtmlTest, NestedSelectStartsASibling)
{
  auto doc = ParseDoc("<body><select><option>a<select><option>b</select>");
  const std::vector<dom::Element*> selects = dom::QuerySelectorAll(*doc, "select");
  ASSERT_EQ(selects.size(), 2u);
  EXPECT_EQ(static_cast<dom::Element*>(selects[0]->parent())->tag_name(), "body");
  EXPECT_EQ(static_cast<dom::Element*>(selects[1]->parent())->tag_name(), "body");
  EXPECT_EQ(selects[0]->TextContent(), "a");
  EXPECT_EQ(selects[1]->TextContent(), "b");
}

TEST(HtmlTest, NonSelectElementsInsideSelectAreIgnored)
{
  auto doc = ParseDoc("<body><select><div>x</div><option>y</select>");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "div").size(), 0u);
  dom::Element* select = dom::QuerySelector(*doc, "select");
  ASSERT_NE(select, nullptr);
  // Characters still make it into the select even though the tags are ignored.
  EXPECT_EQ(select->TextContent(), "xy");
}

TEST(HtmlTest, HrClosesOptionInsideSelect)
{
  auto doc = ParseDoc("<body><select><option>a<hr><option>b</select>");
  dom::Element* select = dom::QuerySelector(*doc, "select");
  ASSERT_NE(select, nullptr);
  const std::vector<dom::Element*> options = dom::QuerySelectorAll(*doc, "option");
  ASSERT_EQ(options.size(), 2u);
  EXPECT_EQ(options[0]->parent(), select);
  EXPECT_EQ(options[1]->parent(), select);
  const std::vector<dom::Element*> hrs = dom::QuerySelectorAll(*doc, "hr");
  ASSERT_EQ(hrs.size(), 1u);
  EXPECT_EQ(hrs[0]->parent(), select);
  EXPECT_EQ(hrs[0]->child_count(), 0u); // void element
  EXPECT_EQ(select->child_count(), 3u); // option, hr, option
}

TEST(HtmlTest, SelectInTableBreaksOutOnTableCell)
{
  auto doc = ParseDoc("<body><table><tr><td><select><option>a<td>b</table>");
  const std::vector<dom::Element*> cells = dom::QuerySelectorAll(*doc, "td");
  ASSERT_EQ(cells.size(), 2u);
  dom::Element* select = dom::QuerySelector(*doc, "select");
  ASSERT_NE(select, nullptr);
  EXPECT_EQ(select->parent(), cells[0]);
  EXPECT_EQ(cells[0]->TextContent(), "a");
  EXPECT_EQ(cells[1]->TextContent(), "b");
}

TEST(HtmlTest, SelectInTableBreaksOutOnTableEndTag)
{
  auto doc = ParseDoc("<body><table><tr><td><select><option>a</table>after");
  dom::Element* table = dom::QuerySelector(*doc, "table");
  ASSERT_NE(table, nullptr);
  dom::Element* select = dom::QuerySelector(*doc, "select");
  ASSERT_NE(select, nullptr);
  EXPECT_EQ(select->TextContent(), "a");
  // The table end tag closed the select and the table; following text belongs
  // to the body, not to the select.
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  EXPECT_NE(body->TextContent().find("after"), std::string::npos);
  EXPECT_EQ(select->TextContent().find("after"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Fragment parsing (WHATWG HTML 13.4 "Parsing HTML fragments"): the context
// element selects the tokenizer state, the insertion mode (13.2.6.1) and the
// tree-construction rules.  These prove the difference from the previous
// behaviour, which parsed every fragment as a full document and extracted the
// <body> children.
// ---------------------------------------------------------------------------

std::unique_ptr<dom::DocumentFragment> ParseFragment(std::string_view html,
                                                     const std::string& context_tag)
{
  dom::Element context(context_tag);
  return Parser(html, context).ParseFragment();
}

TEST(HtmlTest, ReconsumesFinalCharactersAndPreservesTrailingLessThan)
{
  auto doc = ParseDoc("<body><p>left <3");
  ASSERT_NE(Body(*doc), nullptr);
  EXPECT_EQ(Body(*doc)->TextContent(), "left <3");
  for (const std::string tag : {"div", "title", "style", "script"}) {
    for (const std::string text : {"a <3", "a <", "a </3"}) {
      const auto fragment = ParseFragment(text, tag);
      EXPECT_EQ(fragment->TextContent(), text) << tag << " " << text;
    }
  }
}

TEST(HtmlTest, LongRunsPreserveReferencesQuotesAndRawTextBoundaries)
{
  const std::string run = std::string(8192, 'z') + "中文";
  const auto doc =
      ParseDoc("<body><p title='" + run + "&amp;1' data-v=\"" + run + "&quot;2\">" + run +
               "\r\n&amp;" + run + std::string(1, '\0') + "end</p><script>" + run +
               "<2 && a<!-- x -->" + run + "</script><style>" + run + " &amp; <2</style>");
  const auto* p = dom::QuerySelector(*doc, "p");
  const auto* script = dom::QuerySelector(*doc, "script");
  const auto* style = dom::QuerySelector(*doc, "style");
  ASSERT_NE(p, nullptr);
  ASSERT_NE(script, nullptr);
  ASSERT_NE(style, nullptr);
  EXPECT_EQ(p->GetAttribute("title").value_or(""), run + "&1");
  EXPECT_EQ(p->GetAttribute("data-v").value_or(""), run + "\"2");
  EXPECT_EQ(p->TextContent(),
            run + "\n&" + run +
                "\xEF\xBF\xBD"
                "end");
  EXPECT_EQ(script->TextContent(), run + "<2 && a<!-- x -->" + run);
  EXPECT_EQ(style->TextContent(), run + " &amp; <2");
  EXPECT_EQ(ParseFragment(run + "&lt;3", "textarea")->TextContent(), run + "<3");
}

TEST(HtmlTest, FragmentTableContextBuildsRowAndCell)
{
  // <table> context -> "in table": the <tr> is wrapped in an implicit <tbody>
  // and the cell carries the text.  The full-document path produced nothing
  // table-shaped for this fragment.
  auto frag = ParseFragment("<tr><td>x", "table");
  dom::Element* td = dom::QuerySelector(*frag, "td");
  ASSERT_NE(td, nullptr);
  EXPECT_EQ(td->TextContent(), "x");
  dom::Element* tbody = dom::QuerySelector(*frag, "tbody");
  ASSERT_NE(tbody, nullptr);
  EXPECT_EQ(tbody->parent(), frag.get());
}

TEST(HtmlTest, FragmentTbodyContextBuildsRowAndCells)
{
  auto frag = ParseFragment("<tr><td>a<td>b", "tbody");
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "tr").size(), 1u);
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "td").size(), 2u);
  EXPECT_EQ(frag->TextContent(), "ab");
}

TEST(HtmlTest, FragmentDivContextIgnoresStrayTableCell)
{
  // <div> context -> "in body": a stray <td> is a parse error and is ignored
  // (13.2.6.4.7), leaving only the text.
  auto frag = ParseFragment("<td>x", "div");
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "td").size(), 0u);
  ASSERT_NE(frag->first_child(), nullptr);
  EXPECT_EQ(frag->first_child()->node_type(), dom::NodeType::kText);
  EXPECT_EQ(frag->TextContent(), "x");
}

TEST(HtmlTest, FragmentSelectContextProducesSiblingOptions)
{
  auto frag = ParseFragment("<option>a<option>b", "select");
  const auto options = dom::QuerySelectorAll(*frag, "option");
  ASSERT_EQ(options.size(), 2u);
  EXPECT_EQ(options[0]->TextContent(), "a");
  EXPECT_EQ(options[1]->TextContent(), "b");
  EXPECT_EQ(options[0]->parent(), frag.get());
  EXPECT_EQ(options[1]->parent(), frag.get());
}

TEST(HtmlTest, FragmentRcdataContextYieldsText)
{
  // <title> context -> RCDATA: markup is text, so no <b> element is created.
  auto frag = ParseFragment("<b>x</b>", "title");
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "b").size(), 0u);
  ASSERT_NE(frag->first_child(), nullptr);
  EXPECT_EQ(frag->first_child()->node_type(), dom::NodeType::kText);
  EXPECT_EQ(frag->TextContent(), "<b>x</b>");
}

TEST(HtmlTest, FragmentRawtextContextYieldsText)
{
  // <style> context -> RAWTEXT: likewise markup stays text.
  auto frag = ParseFragment("<b>x</b>", "style");
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "b").size(), 0u);
  EXPECT_EQ(frag->TextContent(), "<b>x</b>");
}

TEST(HtmlTest, FragmentPlaintextContextConsumesRestAsText)
{
  auto frag = ParseFragment("<b>x", "plaintext");
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "b").size(), 0u);
  EXPECT_EQ(frag->TextContent(), "<b>x");
}

TEST(HtmlTest, FragmentDoesNotIncludeTheContextElement)
{
  // The context element is not part of the returned fragment; only its parsed
  // children are.
  auto frag = ParseFragment("<span>a</span>", "div");
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "div").size(), 0u);
  ASSERT_NE(dom::QuerySelector(*frag, "span"), nullptr);
  EXPECT_EQ(frag->child_count(), 1u);
}

TEST(HtmlTest, FragmentTemplateContextParsesItsChildren)
{
  // A template context starts in "in template" (13.4), so its children are
  // parsed with the template rules; the fragment is still the parse target
  // because the context element itself is never inserted.
  auto frag = ParseFragment("<div>x</div>", "template");
  dom::Element* div = dom::QuerySelector(*frag, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->TextContent(), "x");
}

TEST(HtmlTest, FragmentTemplateContextRoutesTableContent)
{
  // The "in template" rules send <tr> to "in table body" even in a fragment,
  // so the row and cell are built in the returned fragment (not dropped as
  // stray table content).
  auto frag = ParseFragment("<tr><td>x", "template");
  dom::Element* tr = dom::QuerySelector(*frag, "tr");
  ASSERT_NE(tr, nullptr);
  dom::Element* td = dom::QuerySelector(*tr, "td");
  ASSERT_NE(td, nullptr);
  EXPECT_EQ(td->TextContent(), "x");
  EXPECT_EQ(dom::QuerySelectorAll(*frag, "tbody").size(), 0u);
}

TEST(HtmlTest, FragmentIgnoresStrayHtmlEndTagAndKeepsTrailingContent)
{
  // A </html> with no body element in scope is ignored (13.2.6.4.7), so the
  // trailing comment stays inside the fragment instead of being appended to
  // the synthetic root html element.
  auto frag = ParseFragment("x</html><!--c-->", "div");
  ASSERT_EQ(frag->child_count(), 2u);
  EXPECT_EQ(frag->first_child()->node_type(), dom::NodeType::kText);
  EXPECT_EQ(frag->first_child()->TextContent(), "x");
  EXPECT_EQ(frag->last_child()->node_type(), dom::NodeType::kComment);
  EXPECT_EQ(static_cast<dom::Comment*>(frag->last_child())->data(), "c");
}

// ---------------------------------------------------------------------------
// Foreign content (WHATWG 13.2.6.5): SVG and MathML embedded in HTML.  The
// tree construction dispatcher (13.2.6) sends tokens to these rules whenever
// the adjusted current node is not in the HTML namespace, unless the node is
// an integration point.
// ---------------------------------------------------------------------------

constexpr std::string_view kHtmlNamespace = "http://www.w3.org/1999/xhtml";
constexpr std::string_view kSvgNamespace = "http://www.w3.org/2000/svg";
constexpr std::string_view kMathMlNamespace = "http://www.w3.org/1998/Math/MathML";

// First element child of |parent| whose tag name matches |tag| exactly (SVG
// adjusted names such as "linearGradient" are case-sensitive, so the
// case-insensitive query helpers cannot find them).
dom::Element* ChildByTag(dom::Element* parent, std::string_view tag)
{
  if (parent == nullptr) {
    return nullptr;
  }
  for (dom::Node* child : parent->ChildNodes()) {
    if (child->node_type() == dom::NodeType::kElement &&
        static_cast<dom::Element*>(child)->tag_name() == tag) {
      return static_cast<dom::Element*>(child);
    }
  }
  return nullptr;
}

TEST(HtmlTest, SvgElementsAreInTheSvgNamespace)
{
  auto doc = ParseDoc("<svg><circle/></svg>");
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  EXPECT_EQ(svg->namespace_uri(), kSvgNamespace);
  dom::Element* circle = ChildByTag(svg, "circle");
  ASSERT_NE(circle, nullptr);
  EXPECT_EQ(circle->namespace_uri(), kSvgNamespace);
}

TEST(HtmlTest, SelfClosingForeignElementIsPoppedImmediately)
{
  // <circle/> is self-closing in foreign content, so <rect/> must be its
  // sibling, not its child (the element is not left open).
  auto doc = ParseDoc("<svg><circle/><rect/></svg>");
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  ASSERT_EQ(svg->child_count(), 2u);
  dom::Element* circle = ChildByTag(svg, "circle");
  dom::Element* rect = ChildByTag(svg, "rect");
  ASSERT_NE(circle, nullptr);
  ASSERT_NE(rect, nullptr);
  EXPECT_EQ(circle->parent(), svg);
  EXPECT_EQ(rect->parent(), svg);
  EXPECT_EQ(circle->child_count(), 0u);
  EXPECT_EQ(rect->child_count(), 0u);
}

TEST(HtmlTest, ForeignObjectIsAnHtmlIntegrationPoint)
{
  // <foreignObject> is an SVG HTML integration point: its content is parsed
  // with the HTML rules, so <div> is an HTML element.
  auto doc = ParseDoc("<svg><foreignObject><div>x</div></foreignObject></svg>");
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  dom::Element* foreign_object = ChildByTag(svg, "foreignObject");
  ASSERT_NE(foreign_object, nullptr);
  EXPECT_EQ(foreign_object->namespace_uri(), kSvgNamespace);
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->namespace_uri(), kHtmlNamespace);
  EXPECT_EQ(div->parent(), foreign_object);
  EXPECT_EQ(div->TextContent(), "x");
}

TEST(HtmlTest, SvgTitleAndDescAreHtmlIntegrationPoints)
{
  auto doc = ParseDoc("<svg><desc><div>x</div></desc></svg>");
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  dom::Element* desc = ChildByTag(svg, "desc");
  ASSERT_NE(desc, nullptr);
  EXPECT_EQ(desc->namespace_uri(), kSvgNamespace);
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->namespace_uri(), kHtmlNamespace);
  EXPECT_EQ(div->parent(), desc);
}

TEST(HtmlTest, MathMlElementsAreInTheMathMlNamespace)
{
  auto doc = ParseDoc("<math><mi>x</mi><mn>1</mn></math>");
  dom::Element* math = dom::QuerySelector(*doc, "math");
  ASSERT_NE(math, nullptr);
  EXPECT_EQ(math->namespace_uri(), kMathMlNamespace);
  dom::Element* mi = ChildByTag(math, "mi");
  ASSERT_NE(mi, nullptr);
  EXPECT_EQ(mi->namespace_uri(), kMathMlNamespace);
  EXPECT_EQ(mi->TextContent(), "x");
  dom::Element* mn = ChildByTag(math, "mn");
  ASSERT_NE(mn, nullptr);
  EXPECT_EQ(mn->namespace_uri(), kMathMlNamespace);
  EXPECT_EQ(mn->TextContent(), "1");
}

TEST(HtmlTest, MathMlTextIntegrationPointParsesHtmlContent)
{
  // <mi> is a MathML text integration point: content inside it is parsed with
  // the HTML rules, so <b> is an HTML element (not MathML).
  auto doc = ParseDoc("<math><mi><b>x</b></mi></math>");
  dom::Element* mi = dom::QuerySelector(*doc, "mi");
  ASSERT_NE(mi, nullptr);
  dom::Element* b = ChildByTag(mi, "b");
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->namespace_uri(), kHtmlNamespace);
  EXPECT_EQ(b->TextContent(), "x");
}

TEST(HtmlTest, AnnotationXmlWithHtmlEncodingIsAnIntegrationPoint)
{
  auto doc =
      ParseDoc("<math><annotation-xml encoding=\"text/html\"><div>x</div></annotation-xml></math>");
  dom::Element* math = dom::QuerySelector(*doc, "math");
  ASSERT_NE(math, nullptr);
  dom::Element* annotation = ChildByTag(math, "annotation-xml");
  ASSERT_NE(annotation, nullptr);
  EXPECT_EQ(annotation->namespace_uri(), kMathMlNamespace);
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->namespace_uri(), kHtmlNamespace);
  EXPECT_EQ(div->parent(), annotation);
}

TEST(HtmlTest, HtmlStartTagBreaksOutOfForeignContent)
{
  // <div> is a foreign-content breakout start tag: the open <svg> is popped
  // and the token is reprocessed with the HTML rules.
  auto doc = ParseDoc("<svg><div>x</div></svg>");
  dom::Element* body = Body(*doc);
  ASSERT_NE(body, nullptr);
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->namespace_uri(), kHtmlNamespace);
  EXPECT_EQ(div->parent(), body);
  // The <svg> was popped and left behind empty.
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  EXPECT_EQ(svg->child_count(), 0u);
}

TEST(HtmlTest, ForeignFontWithAttributeBreaksOut)
{
  // "font" breaks out only when it carries a color/face/size attribute.
  auto doc = ParseDoc("<svg><font color=\"red\">x</font></svg>");
  dom::Element* font = dom::QuerySelector(*doc, "font");
  ASSERT_NE(font, nullptr);
  EXPECT_EQ(font->namespace_uri(), kHtmlNamespace);
  EXPECT_EQ(font->parent(), Body(*doc));
}

TEST(HtmlTest, CdataSectionInForeignContentYieldsText)
{
  auto doc = ParseDoc("<svg><![CDATA[<b>raw</b>]]></svg>");
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  // The CDATA content is a single text child; the markup inside is not parsed.
  ASSERT_NE(svg->first_child(), nullptr);
  EXPECT_EQ(svg->first_child()->node_type(), dom::NodeType::kText);
  EXPECT_EQ(svg->TextContent(), "<b>raw</b>");
  EXPECT_EQ(dom::QuerySelectorAll(*doc, "b").size(), 0u);
}

TEST(HtmlTest, CdataSectionOutsideForeignContentIsAComment)
{
  // cdata-in-html-content: without a foreign adjusted current node, "[CDATA["
  // starts a bogus comment rather than a CDATA section.
  auto doc = ParseDoc("<div><![CDATA[raw]]></div>");
  dom::Element* div = dom::QuerySelector(*doc, "div");
  ASSERT_NE(div, nullptr);
  ASSERT_NE(div->first_child(), nullptr);
  EXPECT_EQ(div->first_child()->node_type(), dom::NodeType::kComment);
  EXPECT_EQ(static_cast<dom::Comment*>(div->first_child())->data(), "[CDATA[raw]]");
}

TEST(HtmlTest, SvgTagNamesAreAdjustedToCamelCase)
{
  auto doc = ParseDoc("<svg><lineargradient/></svg>");
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  ASSERT_EQ(svg->child_count(), 1u);
  dom::Element* gradient = static_cast<dom::Element*>(svg->first_child());
  EXPECT_EQ(gradient->tag_name(), "linearGradient");
  EXPECT_EQ(gradient->namespace_uri(), kSvgNamespace);
}

TEST(HtmlTest, SvgAttributeNamesAreAdjusted)
{
  auto doc = ParseDoc("<svg viewbox=\"0 0 10 10\"></svg>");
  dom::Element* svg = dom::QuerySelector(*doc, "svg");
  ASSERT_NE(svg, nullptr);
  EXPECT_EQ(svg->GetAttribute("viewBox"), "0 0 10 10");
  EXPECT_FALSE(svg->GetAttribute("viewbox").has_value());
}

// <dialog> elements are DOM HTMLDialogElements (their returnValue and modal
// state live on the element), while the HTML parser keeps their children and
// attributes intact.
TEST(HtmlTest, DialogElementsUseHTMLDialogElement)
{
  auto doc = ParseDoc("<dialog id=\"d\" open><p>Hello</p></dialog>");
  dom::Element* dialog = dom::QuerySelector(*doc, "#d");
  ASSERT_NE(dialog, nullptr);
  EXPECT_NE(dialog->AsDialog(), nullptr);
  EXPECT_TRUE(dialog->HasAttribute("open"));
  EXPECT_EQ(dialog->TextContent(), "Hello");
  // Ordinary elements are not dialog elements.
  auto other = ParseDoc("<div id=\"d\">x</div>");
  dom::Element* div = dom::QuerySelector(*other, "#d");
  ASSERT_NE(div, nullptr);
  EXPECT_EQ(div->AsDialog(), nullptr);
}

// <progress> and <meter> are ordinary element trees in the DOM: their fallback
// children stay in the tree (layout/replaced sizing hides them), and the tags
// parse as written.
TEST(HtmlTest, GaugeElementsKeepFallbackContent)
{
  auto doc = ParseDoc("<progress id=\"p\" value=\"1\">fallback</progress>"
                      "<meter id=\"m\">fallback</meter>");
  dom::Element* progress = dom::QuerySelector(*doc, "#p");
  dom::Element* meter = dom::QuerySelector(*doc, "#m");
  ASSERT_NE(progress, nullptr);
  ASSERT_NE(meter, nullptr);
  EXPECT_EQ(progress->tag_name(), "progress");
  EXPECT_EQ(meter->tag_name(), "meter");
  EXPECT_EQ(progress->TextContent(), "fallback");
  EXPECT_EQ(meter->TextContent(), "fallback");
  EXPECT_EQ(progress->GetAttribute("value"), "1");
}

} // namespace
} // namespace neko::html
