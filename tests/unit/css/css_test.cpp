#include "neko/css/color.h"
#include "neko/css/parser.h"
#include "neko/css/selector.h"
#include "neko/css/stylesheet.h"
#include "neko/css/tokenizer.h"
#include "neko/css/value.h"
#include "neko/dom/query.h"

#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <string_view>

namespace neko::css {
namespace {

// Builds a small DOM tree for selector matching tests.
std::unique_ptr<dom::Document> MakeTree()
{
  auto doc = std::make_unique<dom::Document>();
  auto html = std::make_unique<dom::Element>("html");
  auto body = std::make_unique<dom::Element>("body");
  auto main = std::make_unique<dom::Element>("div");
  main->SetAttribute("id", "main");
  main->SetAttribute("class", "content note");
  main->SetAttribute("lang", "en-US");
  auto p1 = std::make_unique<dom::Element>("p");
  p1->SetAttribute("class", "note");
  main->AppendChild(std::move(p1));
  auto p2 = std::make_unique<dom::Element>("p");
  dom::Element* p2_raw = p2.get();
  main->AppendChild(std::move(p2));
  auto span = std::make_unique<dom::Element>("span");
  p2_raw->AppendChild(std::move(span));
  body->AppendChild(std::move(main));
  html->AppendChild(std::move(body));
  doc->AppendChild(std::move(html));
  return doc;
}

dom::Element* ById(dom::Document& doc, std::string_view id)
{
  return dom::QuerySelector(doc, std::string("#") + std::string(id));
}

TEST(CssColorTest, HexColors)
{
  const auto c1 = ParseColor("#f00");
  ASSERT_TRUE(c1.has_value());
  EXPECT_EQ(c1.value(), (Color{255, 0, 0, 255}));

  const auto c2 = ParseColor("#ff0000");
  ASSERT_TRUE(c2.has_value());
  EXPECT_EQ(c2.value(), (Color{255, 0, 0, 255}));

  const auto c3 = ParseColor("#00ff0080");
  ASSERT_TRUE(c3.has_value());
  EXPECT_EQ(c3.value(), (Color{0, 255, 0, 128}));

  EXPECT_FALSE(ParseColor("#xyz").has_value());
  EXPECT_FALSE(ParseColor("#ff").has_value());
}

TEST(CssColorTest, RgbFunction)
{
  const auto c1 = ParseColor("rgb(255, 0, 128)");
  ASSERT_TRUE(c1.has_value());
  EXPECT_EQ(c1.value(), (Color{255, 0, 128, 255}));

  const auto c2 = ParseColor("rgba(0, 128, 255, 0.5)");
  ASSERT_TRUE(c2.has_value());
  EXPECT_EQ(c2.value().r, 0);
  EXPECT_EQ(c2.value().g, 128);
  EXPECT_EQ(c2.value().b, 255);
  EXPECT_EQ(c2.value().a, 128);

  const auto c3 = ParseColor("rgb(100%, 0%, 50%)");
  ASSERT_TRUE(c3.has_value());
  EXPECT_EQ(c3.value(), (Color{255, 0, 128, 255}));

  EXPECT_FALSE(ParseColor("rgb(300)").has_value());
}

TEST(CssColorTest, NamedColors)
{
  EXPECT_EQ(ParseColor("red").value(), (Color{255, 0, 0, 255}));
  EXPECT_EQ(ParseColor("black").value(), (Color{0, 0, 0, 255}));
  EXPECT_EQ(ParseColor("white").value(), (Color{255, 255, 255, 255}));
  EXPECT_EQ(ParseColor("transparent").value(), (Color{0, 0, 0, 0}));
  EXPECT_EQ(ParseColor("Blue").value(), (Color{0, 0, 255, 255}));
  EXPECT_FALSE(ParseColor("notacolor").has_value());
}

TEST(CssValueTest, AbsoluteLengthsUseCanonicalCssPixels)
{
  for (const auto unit : {"1in", "72pt", "6pc", "2.54cm", "25.4mm", "101.6Q"}) {
    SCOPED_TRACE(unit);
    const auto value = ParseCssValue(unit);
    EXPECT_EQ(value.type, CssValue::Type::kLength);
    EXPECT_EQ(value.unit, "px");
    EXPECT_NEAR(value.value, 96.0f, 0.0001f);
  }
  EXPECT_FLOAT_EQ(ParseCssValue("-4.5PT").value, -6.0f);
  EXPECT_NE(ParseCssValue("12pts").type, CssValue::Type::kLength);
}

TEST(CssValueTest, ParseValues)
{
  CssValue v1 = ParseCssValue("red");
  EXPECT_EQ(v1.type, CssValue::Type::kColor);

  CssValue v2 = ParseCssValue("10px");
  EXPECT_EQ(v2.type, CssValue::Type::kLength);
  EXPECT_EQ(v2.value, 10.0f);
  EXPECT_EQ(v2.unit, "px");

  CssValue v3 = ParseCssValue("1.5em");
  EXPECT_EQ(v3.type, CssValue::Type::kLength);
  EXPECT_EQ(v3.value, 1.5f);
  EXPECT_EQ(v3.unit, "em");

  CssValue v4 = ParseCssValue("50%");
  EXPECT_EQ(v4.type, CssValue::Type::kLength);
  EXPECT_TRUE(v4.is_percent);

  CssValue v5 = ParseCssValue("42");
  EXPECT_EQ(v5.type, CssValue::Type::kNumber);
  EXPECT_EQ(v5.number, 42.0f);

  CssValue v6 = ParseCssValue("block");
  EXPECT_EQ(v6.type, CssValue::Type::kKeyword);
  EXPECT_TRUE(IsKeyword(v6, "block"));
  EXPECT_FALSE(IsKeyword(v6, "inline"));
}

TEST(CssSelectorTest, TypeAndClassAndId)
{
  auto doc = MakeTree();
  dom::Element* main = ById(*doc, "main");
  ASSERT_NE(main, nullptr);

  std::vector<ComplexSelector> s1 = ParseSelectorList("div");
  ASSERT_EQ(s1.size(), 1u);
  EXPECT_TRUE(MatchesSelector(*main, s1[0]));

  std::vector<ComplexSelector> s2 = ParseSelectorList(".content");
  ASSERT_EQ(s2.size(), 1u);
  EXPECT_TRUE(MatchesSelector(*main, s2[0]));

  std::vector<ComplexSelector> s3 = ParseSelectorList("div#main.note");
  ASSERT_EQ(s3.size(), 1u);
  EXPECT_TRUE(MatchesSelector(*main, s3[0]));

  std::vector<ComplexSelector> s4 = ParseSelectorList("p");
  ASSERT_EQ(s4.size(), 1u);
  EXPECT_FALSE(MatchesSelector(*main, s4[0]));
}

// An escaped class selector (.con\\74 ent == .content; 0x74 is 't') matches
// the decoded name -- the same escape decoding the tokenizer applies.
TEST(CssSelectorTest, EscapedClassSelectorMatchesDecodedName)
{
  auto doc = MakeTree();
  dom::Element* main = ById(*doc, "main");
  ASSERT_NE(main, nullptr);

  const std::vector<ComplexSelector> escaped = ParseSelectorList(".con\\74 ent");
  ASSERT_EQ(escaped.size(), 1u);
  EXPECT_TRUE(MatchesSelector(*main, escaped[0]));
  const std::vector<ComplexSelector> wrong = ParseSelectorList(".con\\74 entx");
  ASSERT_EQ(wrong.size(), 1u);
  EXPECT_FALSE(MatchesSelector(*main, wrong[0]));
}

TEST(CssSelectorTest, AttributeSelectors)
{
  auto doc = MakeTree();
  dom::Element* main = ById(*doc, "main");

  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("[lang]")[0]));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("[lang=en-US]")[0]));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("[lang|=en]")[0]));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("[class~=note]")[0]));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("[lang^=en]")[0]));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("[class$=note]")[0]));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("[lang*=US]")[0]));
  EXPECT_FALSE(MatchesSelector(*main, ParseSelectorList("[lang=fr]")[0]));
}

TEST(CssSelectorTest, AttributeEmptyValueNeverMatchesSubstringOps)
{
  auto doc = MakeTree();
  dom::Element* main = ById(*doc, "main");
  ASSERT_NE(main, nullptr);
  ASSERT_TRUE(main->GetAttribute("lang").has_value());

  // An empty value with ^= $= *= |= ~= is a substring/prefix/suffix of every
  // string; per CSS Selectors these must never match.
  EXPECT_FALSE(MatchesSelector(*main, ParseSelectorList("[lang^=\"\"]")[0]));
  EXPECT_FALSE(MatchesSelector(*main, ParseSelectorList("[lang$=\"\"]")[0]));
  EXPECT_FALSE(MatchesSelector(*main, ParseSelectorList("[lang*=\"\"]")[0]));
  EXPECT_FALSE(MatchesSelector(*main, ParseSelectorList("[lang|=\"\"]")[0]));
  EXPECT_FALSE(MatchesSelector(*main, ParseSelectorList("[lang~=\"\"]")[0]));
}

TEST(CssSelectorTest, AttributeEqualsEmptyValueMatchesEmpty)
{
  auto doc = MakeTree();
  dom::Element* div = ById(*doc, "main");
  ASSERT_NE(div, nullptr);
  div->SetAttribute("data-empty", "");

  // "=" with an empty value matches an attribute whose value is empty.
  EXPECT_TRUE(MatchesSelector(*div, ParseSelectorList("[data-empty=\"\"]")[0]));
}

TEST(CssSelectorTest, Combinators)
{
  auto doc = MakeTree();
  dom::Element* span = dom::QuerySelector(*doc, "span");
  ASSERT_NE(span, nullptr);

  EXPECT_TRUE(MatchesSelector(*span, ParseSelectorList("body div p span")[0]));
  EXPECT_TRUE(MatchesSelector(*span, ParseSelectorList("p > span")[0]));
  EXPECT_FALSE(MatchesSelector(*span, ParseSelectorList("body > span")[0]));
  EXPECT_TRUE(MatchesSelector(*span, ParseSelectorList("p + p span")[0]));
}

TEST(CssSelectorTest, PseudoClasses)
{
  auto doc = MakeTree();
  const std::vector<dom::Element*> ps = dom::QuerySelectorAll(*doc, "p");
  ASSERT_EQ(ps.size(), 2u);
  dom::Element* p1 = ps[0];
  dom::Element* p2 = ps[1];

  EXPECT_TRUE(MatchesSelector(*p1, ParseSelectorList("p:first-child")[0]));
  EXPECT_FALSE(MatchesSelector(*p2, ParseSelectorList("p:first-child")[0]));
  EXPECT_TRUE(MatchesSelector(*p2, ParseSelectorList("p:last-child")[0]));
  EXPECT_TRUE(MatchesSelector(*p1, ParseSelectorList("p:nth-child(1)")[0]));
  EXPECT_TRUE(MatchesSelector(*p2, ParseSelectorList("p:nth-child(2)")[0]));
  EXPECT_TRUE(MatchesSelector(*p2, ParseSelectorList("p:nth-child(2n)")[0]));
}

TEST(CssSelectorTest, TypePseudoClasses)
{
  // :nth-of-type / :first-of-type / :last-of-type count element siblings of
  // the same tag (Selectors 4 §4.6).  Real pages use them to reveal feed
  // items by position (`.feed-card:nth-of-type(n+12){display:none}`).
  auto doc = std::make_unique<dom::Document>();
  auto html = std::make_unique<dom::Element>("html");
  auto body = std::make_unique<dom::Element>("body");
  // Sequence: div, p, div, p, p  (children of body).
  std::vector<dom::Element*> divs;
  std::vector<dom::Element*> ps;
  for (int i = 0; i < 2; ++i) {
    auto p_before = std::make_unique<dom::Element>("p");
    ps.push_back(p_before.get());
    body->AppendChild(std::move(p_before));
    auto d = std::make_unique<dom::Element>("div");
    divs.push_back(d.get());
    body->AppendChild(std::move(d));
  }
  for (int i = 0; i < 2; ++i) {
    auto p = std::make_unique<dom::Element>("p");
    ps.push_back(p.get());
    body->AppendChild(std::move(p));
  }
  html->AppendChild(std::move(body));
  doc->AppendChild(std::move(html));

  // divs are the 1st and 2nd of their type even though they are children
  // #2 and #4 overall.
  EXPECT_TRUE(MatchesSelector(*divs[0], ParseSelectorList("div:first-of-type")[0]));
  EXPECT_FALSE(MatchesSelector(*divs[1], ParseSelectorList("div:first-of-type")[0]));
  EXPECT_TRUE(MatchesSelector(*divs[1], ParseSelectorList("div:nth-of-type(2)")[0]));
  EXPECT_FALSE(MatchesSelector(*divs[1], ParseSelectorList("div:nth-of-type(1)")[0]));
  EXPECT_TRUE(MatchesSelector(*divs[1], ParseSelectorList("div:last-of-type")[0]));
  // p children: #1, #2, #3, #4 of type p.
  EXPECT_TRUE(MatchesSelector(*ps[0], ParseSelectorList("p:first-of-type")[0]));
  EXPECT_TRUE(MatchesSelector(*ps[3], ParseSelectorList("p:last-of-type")[0]));
  EXPECT_FALSE(MatchesSelector(*ps[2], ParseSelectorList("p:last-of-type")[0]));
  EXPECT_TRUE(MatchesSelector(*ps[2], ParseSelectorList("p:nth-of-type(3)")[0]));
  EXPECT_TRUE(MatchesSelector(*ps[3], ParseSelectorList("p:nth-of-type(2n)")[0]));
  EXPECT_FALSE(MatchesSelector(*ps[2], ParseSelectorList("p:nth-of-type(2n)")[0]));
  // The n+12 feed pattern: the 12th of its type matches, the 11th does not.
  auto doc2 = std::make_unique<dom::Document>();
  auto root = std::make_unique<dom::Element>("div");
  std::vector<dom::Element*> cards;
  for (int i = 0; i < 13; ++i) {
    auto card = std::make_unique<dom::Element>("div");
    card->SetAttribute("class", "feed-card");
    cards.push_back(card.get());
    root->AppendChild(std::move(card));
  }
  doc2->AppendChild(std::move(root));
  EXPECT_FALSE(MatchesSelector(*cards[10], ParseSelectorList(".feed-card:nth-of-type(n+12)")[0]));
  EXPECT_TRUE(MatchesSelector(*cards[11], ParseSelectorList(".feed-card:nth-of-type(n+12)")[0]));
  EXPECT_TRUE(MatchesSelector(*cards[12], ParseSelectorList(".feed-card:nth-of-type(n+12)")[0]));
}

TEST(CssSelectorTest, LinkPseudoClasses)
{
  auto doc = std::make_unique<dom::Document>();
  auto html = std::make_unique<dom::Element>("html");
  auto body = std::make_unique<dom::Element>("body");
  auto a = std::make_unique<dom::Element>("a");
  a->SetAttribute("href", "https://example.com/");
  dom::Element* a_raw = a.get();
  body->AppendChild(std::move(a));
  auto anchor = std::make_unique<dom::Element>("a"); // no href: not a hyperlink
  dom::Element* anchor_raw = anchor.get();
  body->AppendChild(std::move(anchor));
  html->AppendChild(std::move(body));
  doc->AppendChild(std::move(html));

  // :link and :any-link match an <a> that has an href.
  EXPECT_TRUE(MatchesSelector(*a_raw, ParseSelectorList("a:link")[0]));
  EXPECT_TRUE(MatchesSelector(*a_raw, ParseSelectorList("a:any-link")[0]));
  EXPECT_FALSE(MatchesSelector(*anchor_raw, ParseSelectorList("a:link")[0]));
  // :visited never matches (no visited-state tracking; CSS2.2 §5.11.2).
  EXPECT_FALSE(MatchesSelector(*a_raw, ParseSelectorList("a:visited")[0]));
}

TEST(CssSelectorTest, DynamicPseudoClasses)
{
  auto doc = MakeTree();
  dom::Element* span = dom::QuerySelector(*doc, "span");
  dom::Element* main = ById(*doc, "main");
  const std::vector<dom::Element*> ps = dom::QuerySelectorAll(*doc, "p");
  ASSERT_NE(span, nullptr);
  ASSERT_NE(main, nullptr);
  ASSERT_EQ(ps.size(), 2u);

  // Without interaction state, :hover/:active never match.
  EXPECT_FALSE(MatchesSelector(*span, ParseSelectorList("span:hover")[0]));
  EXPECT_FALSE(MatchesSelector(*span, ParseSelectorList("span:active")[0]));

  // With the span hovered, :hover matches the span and each of its ancestors
  // (so ".dropdown:hover .dropdown-content" works), but not a sibling.
  MatchState hover{span, nullptr};
  EXPECT_TRUE(MatchesSelector(*span, ParseSelectorList("span:hover")[0], &hover));
  EXPECT_TRUE(MatchesSelector(*ps[1], ParseSelectorList("p:hover")[0], &hover));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("div:hover")[0], &hover));
  EXPECT_FALSE(MatchesSelector(*ps[0], ParseSelectorList("p:hover")[0], &hover));

  // :active is independent of :hover.
  MatchState active{nullptr, ps[0]};
  EXPECT_TRUE(MatchesSelector(*ps[0], ParseSelectorList("p:active")[0], &active));
  EXPECT_FALSE(MatchesSelector(*span, ParseSelectorList("span:active")[0], &active));
}

TEST(CssSelectorTest, NthChildWithPlusParses)
{
  // The '+' inside :nth-child(An+B) must not be mistaken for a sibling
  // combinator (regression: the complex-selector scanner only tracked []).
  auto doc = MakeTree();
  const std::vector<dom::Element*> ps = dom::QuerySelectorAll(*doc, "p");
  ASSERT_EQ(ps.size(), 2u);
  dom::Element* p1 = ps[0];
  dom::Element* p2 = ps[1];
  EXPECT_EQ(ParseSelectorList("p:nth-child(2n+1)").size(), 1u);
  EXPECT_EQ(ParseSelectorList("p:nth-child(2n + 1)").size(), 1u);
  EXPECT_EQ(ParseSelectorList("p:nth-child(-n+3)").size(), 1u);
  EXPECT_TRUE(MatchesSelector(*p1, ParseSelectorList("p:nth-child(2n+1)")[0]));
  EXPECT_FALSE(MatchesSelector(*p2, ParseSelectorList("p:nth-child(2n+1)")[0]));
}

TEST(CssSelectorTest, NotPseudoClass)
{
  // :not(.class) / :not(#id) — used by Baidu's homepage
  // (`body:not(.home-index-middle) #chat-textarea { min-height: 28px }`).
  auto doc = MakeTree();
  const std::vector<dom::Element*> ps = dom::QuerySelectorAll(*doc, "p");
  ASSERT_EQ(ps.size(), 2u);
  ASSERT_EQ(ParseSelectorList("p:not(.note)").size(), 1u);
  EXPECT_FALSE(MatchesSelector(*ps[0], ParseSelectorList("p:not(.note)")[0]));
  EXPECT_TRUE(MatchesSelector(*ps[1], ParseSelectorList("p:not(.note)")[0]));
  EXPECT_TRUE(MatchesSelector(*ps[0], ParseSelectorList("p:not(.missing)")[0]));
  dom::Element* main = ById(*doc, "main");
  ASSERT_NE(main, nullptr);
  EXPECT_FALSE(MatchesSelector(*main, ParseSelectorList("div:not(#main)")[0]));
  EXPECT_TRUE(MatchesSelector(*main, ParseSelectorList("div:not(#other)")[0]));
}

TEST(CssSelectorTest, HasPseudoClass)
{
  // :has(<relative selector list>) (Selectors 4 §4.5) -- Baidu's pages use it
  // heavily (html:has(.feed-list-wrapper), .mnav:has(.s-top-ai-tab-container)).
  auto doc = MakeTree();
  dom::Element* main = ById(*doc, "main");
  dom::Element* body = dom::QuerySelector(*doc, "body");
  ASSERT_NE(main, nullptr);
  ASSERT_NE(body, nullptr);

  const auto matches = [](const dom::Element& element, const char* selector) {
    const std::vector<ComplexSelector> list = ParseSelectorList(selector);
    EXPECT_EQ(list.size(), 1u) << selector;
    return !list.empty() && MatchesSelector(element, list[0]);
  };

  // Descendant argument.
  EXPECT_TRUE(matches(*main, "div:has(p)"));
  EXPECT_TRUE(matches(*main, "div:has(.note)"));
  EXPECT_FALSE(matches(*main, "div:has(ul)"));
  // The anchor itself must not count as a descendant.
  EXPECT_FALSE(matches(*main, "div:has(#main)"));

  // Relative combinators: child, next sibling, subsequent sibling.
  EXPECT_TRUE(matches(*main, "div:has(> p)"));
  EXPECT_TRUE(matches(*main, "div:has(> p > span)"));
  EXPECT_FALSE(matches(*main, "div:has(> span)"));
  EXPECT_TRUE(matches(*main, "div:has(p + p)"));
  EXPECT_TRUE(matches(*main, "div:has(p ~ p)"));

  // A selector list argument matches when any part does.
  EXPECT_TRUE(matches(*main, "div:has(ul, span)"));
  // Combined with :not(), as Baidu writes it.
  EXPECT_TRUE(matches(*body, "body:not(:has(ul))"));
  EXPECT_FALSE(matches(*body, "body:not(:has(p))"));

  // Specificity of :has() is that of its most specific argument.
  EXPECT_EQ(SelectorSpecificity(ParseSelectorList("div:has(p)")[0]), (Specificity{0, 0, 2}));
  EXPECT_EQ(SelectorSpecificity(ParseSelectorList("div:has(#x)")[0]), (Specificity{1, 0, 1}));
}

TEST(CssSelectorTest, Specificity)
{
  auto doc = MakeTree();
  dom::Element* main = ById(*doc, "main");

  const Specificity type = MatchingSpecificity(*main, "div");
  EXPECT_EQ(type, (Specificity{0, 0, 1}));

  const Specificity cls = MatchingSpecificity(*main, ".content");
  EXPECT_EQ(cls, (Specificity{0, 1, 0}));

  const Specificity id = MatchingSpecificity(*main, "#main");
  EXPECT_EQ(id, (Specificity{1, 0, 0}));

  const Specificity combined = MatchingSpecificity(*main, "div#main.content");
  EXPECT_EQ(combined, (Specificity{1, 1, 1}));

  const Specificity none = MatchingSpecificity(*main, "p");
  EXPECT_EQ(none, (Specificity{0, 0, 0}));
}

TEST(CssParserTest, ParseStyleSheet)
{
  const StyleSheet sheet = ParseStyleSheet("p { color: red; margin: 0; }\n"
                                           ".note { font-size: 14px !important; }\n"
                                           "@media screen { div { display: block; } }\n"
                                           "@import url(other.css);");

  ASSERT_EQ(sheet.rules.size(), 2u);
  EXPECT_EQ(sheet.rules[0].selectors.size(), 1u);
  EXPECT_EQ(sheet.rules[0].declarations.size(), 2u);
  EXPECT_EQ(sheet.rules[0].declarations[0].property, "color");
  EXPECT_EQ(sheet.rules[0].declarations[0].value, "red");
  EXPECT_FALSE(sheet.rules[0].declarations[0].important);

  EXPECT_EQ(sheet.rules[1].declarations[0].property, "font-size");
  EXPECT_EQ(sheet.rules[1].declarations[0].value, "14px");
  EXPECT_TRUE(sheet.rules[1].declarations[0].important);

  ASSERT_EQ(sheet.at_rules.size(), 2u);
  EXPECT_EQ(sheet.at_rules[0].name, "media");
  ASSERT_EQ(sheet.at_rules[0].rules.size(), 1u);
  EXPECT_EQ(sheet.at_rules[0].rules[0].declarations[0].property, "display");
  EXPECT_EQ(sheet.at_rules[1].name, "import");
}

TEST(CssParserTest, SelectorList)
{
  const StyleSheet sheet = ParseStyleSheet("h1, h2, .title { color: black; }");
  ASSERT_EQ(sheet.rules.size(), 1u);
  EXPECT_EQ(sheet.rules[0].selectors.size(), 3u);
}

TEST(CssParserTest, SemicolonInsideQualifiedRulePreludeDoesNotStartANewRule)
{
  // CSS Syntax 3 §5.4.4: a qualified rule's prelude runs to `{`.  Baidu's
  // CSS contains `.a #p&gt;:not(.x){...}` (an HTML-escaped `>` inside a
  // <style> raw-text element).  Stopping the prelude at `;` re-parsed the
  // tail `:not(.x){...}` as a fresh rule, which then matched nearly every
  // element and set `html { display: none }`.
  const StyleSheet sheet = ParseStyleSheet(".a #p&gt;:not(.x){width:111px}");
  ASSERT_EQ(sheet.rules.size(), 1u) << "the escaped text must stay in one rule";
  EXPECT_TRUE(sheet.rules[0].selectors.empty()) << "the selector is invalid and must match nothing";
  EXPECT_EQ(sheet.rules[0].declarations.size(), 1u);

  const StyleSheet valid = ParseStyleSheet(".a #p > :not(.x){width:111px}");
  ASSERT_EQ(valid.rules.size(), 1u);
  ASSERT_EQ(valid.rules[0].selectors.size(), 1u);
  EXPECT_EQ(valid.rules[0].selectors[0].compounds.size(), 3u);
}

TEST(CssParserTest, DeclarationsKeepNestedDelimitersAndDetectOnlyTrailingPriority)
{
  auto declarations = ParseDeclarationBlock(
      "background-image:url(data:image/png;base64,AAAA); --X: fn(a!b; [1;2]); "
      "color: red ! /* note */ IMPORTANT ; --Y: { foo: x; bar: y }; width: 2px;");
  ASSERT_EQ(declarations.size(), 5U);
  EXPECT_EQ(declarations[0].value, "url(data:image/png;base64,AAAA)");
  EXPECT_EQ(declarations[1].value, "fn(a!b; [1;2])");
  EXPECT_FALSE(declarations[1].important);
  EXPECT_EQ(declarations[2].value, "red");
  EXPECT_TRUE(declarations[2].important);
  EXPECT_EQ(declarations[3].value, "{ foo: x; bar: y }");
  EXPECT_EQ(declarations[4].value, "2px");
  const auto quoted = ParseDeclarationBlock("content: 'wow!important'; --data: thing(!important);");
  ASSERT_EQ(quoted.size(), 2U);
  EXPECT_FALSE(quoted[0].important);
  EXPECT_FALSE(quoted[1].important);
  EXPECT_EQ(quoted[1].value, "thing(!important)");
}

TEST(CssParserTest, SinglePropertyParsingRejectsDeclarationBoundariesAndPriority)
{
  for (const auto value : {"red; width:20px",
                           "red;",
                           "red}",
                           "red !important",
                           "red !important blue",
                           "var(--broken",
                           "red]"}) {
    EXPECT_FALSE(ParseSingleProperty("color", value)) << value;
  }
  EXPECT_FALSE(ParseSingleProperty("color: blue; height", "10px"));
  const auto prop = ParseSingleProperty("BACKGROUND-IMAGE", "url(data:image/png;base64,AAAA)");
  ASSERT_TRUE(prop);
  EXPECT_EQ(prop->property, "background-image");
  EXPECT_EQ(prop->value, "url(data:image/png;base64,AAAA)");
  const auto variable = ParseSingleProperty("--Case", "'a;b'");
  ASSERT_TRUE(variable);
  EXPECT_EQ(variable->property, "--Case");
  EXPECT_EQ(variable->value, "\"a;b\"");
}

TEST(CssParserTest, DeclarationBlock)
{
  const std::vector<Declaration> decls =
      ParseDeclarationBlock("color: red; margin: 4px; background: #fff;");
  ASSERT_EQ(decls.size(), 3u);
  EXPECT_EQ(decls[0].property, "color");
  EXPECT_EQ(decls[0].value, "red");
  EXPECT_EQ(decls[2].value, "#fff");
}

TEST(CssParserTest, DeclarationPropertyNamesAreAsciiLowercased)
{
  // Regression: property names were taken verbatim from the token text while
  // tag names, attribute names and at-keywords were lowercased.  The cascade
  // matches declarations byte-exactly, so `DIV { COLOR: RED }` silently
  // matched nothing -- an entire stylesheet written in non-canonical case was
  // dropped with no error.
  const std::vector<Declaration> decls =
      ParseDeclarationBlock("COLOR: red; Margin: 4px; BACKGROUND: #fff;");
  ASSERT_EQ(decls.size(), 3u);
  EXPECT_EQ(decls[0].property, "color");
  EXPECT_EQ(decls[1].property, "margin");
  EXPECT_EQ(decls[2].property, "background");
  // Mixed case normalises too.
  EXPECT_EQ(ParseDeclarationBlock("DiSpLaY: block")[0].property, "display");
}

TEST(CssParserTest, CustomPropertyNamesKeepTheirCase)
{
  // CSS Variables 1 section 3: custom property names are case-*sensitive*,
  // unlike every other property name.  --MyVar and --myvar are different
  // properties, so the lowercasing must not touch them.
  const std::vector<Declaration> decls = ParseDeclarationBlock("--MyVar: 10px; --myvar: 20px;");
  ASSERT_EQ(decls.size(), 2u);
  EXPECT_EQ(decls[0].property, "--MyVar");
  EXPECT_EQ(decls[1].property, "--myvar");
  EXPECT_NE(decls[0].property, decls[1].property);
}

TEST(CssParserTest, AtKeywordNamesAreAsciiLowercased)
{
  // The cascade dispatches on exact matches such as at_rule.name == "media"
  // and at_rule.name == "font-face", so an uppercase at-keyword had all of
  // its rules silently discarded.
  const StyleSheet sheet = ParseStyleSheet("@MEDIA screen { p { color: red } }");
  ASSERT_EQ(sheet.at_rules.size(), 1u);
  EXPECT_EQ(sheet.at_rules[0].name, "media");
  // @FONT-FACE must be recognised too, or web fonts are silently dropped.
  const StyleSheet fonts = ParseStyleSheet("@FONT-FACE { font-family: X; src: url(a.woff2) }");
  ASSERT_EQ(fonts.font_faces.size(), 1u);
  EXPECT_EQ(fonts.font_faces[0].family, "X");
  // Lowercase still works unchanged.
  EXPECT_EQ(ParseStyleSheet("@media print { p { color: red } }").at_rules[0].name, "media");
}

TEST(CssParserTest, MalformedInputIsTolerated)
{
  const StyleSheet sheet = ParseStyleSheet("p { color: red } div {");
  // The first rule parses; the second (unclosed) rule is tolerated.
  ASSERT_GE(sheet.rules.size(), 1u);
  EXPECT_EQ(sheet.rules[0].declarations[0].property, "color");
}

// Regression: a stray ";" after a selector (no block follows) must not stall
// the parser in an infinite loop pushing empty rules.  Real pages (e.g.
// Baidu's homepage) contain "foo;" fragments and @font-face bodies made of
// raw declarations separated by ";".
TEST(CssParserTest, StraySemicolonAfterSelectorIsSkipped)
{
  // CSS Syntax 3 §5.4.4: the prelude of a qualified rule runs to `{`, so
  // `p; .note` is ONE prelude.  It is not a valid selector list, so the whole
  // rule is dropped -- browsers do the same; the declarations must not be
  // re-attached to the tail `.note`.
  const StyleSheet sheet = ParseStyleSheet("p; .note { color: red; }");
  ASSERT_EQ(sheet.rules.size(), 1u);
  EXPECT_TRUE(sheet.rules[0].selectors.empty()) << "the tail must not become its own matching rule";
}

TEST(CssParserTest, TrailingSemicolonDoesNotHang)
{
  const StyleSheet sheet = ParseStyleSheet("p { color: red };");
  ASSERT_EQ(sheet.rules.size(), 1u);
  EXPECT_EQ(sheet.rules[0].declarations[0].value, "red");
}

TEST(CssParserTest, FontFaceBodyDoesNotHang)
{
  // @font-face bodies are raw declarations separated by ";", not nested
  // qualified rules.  This previously stalled the at-rule loop forever.
  const StyleSheet sheet =
      ParseStyleSheet("@font-face{font-family:cIconfont;src:url('a.eot');src:url('b.woff2') "
                      "format('woff2')}.x{color:blue}");
  ASSERT_EQ(sheet.at_rules.size(), 1u);
  EXPECT_EQ(sheet.at_rules[0].name, "font-face");
  // The following rule must still be parsed (the block was consumed).
  ASSERT_EQ(sheet.rules.size(), 1u);
  EXPECT_EQ(sheet.rules[0].declarations[0].property, "color");
  EXPECT_EQ(sheet.rules[0].declarations[0].value, "blue");
}

// @font-face rules are extracted with their family, best-format URL and
// weight/style descriptors.
TEST(CssParserTest, FontFaceRuleExtracted)
{
  const StyleSheet sheet =
      ParseStyleSheet("@font-face {"
                      "  font-family: \"cos-icon\";"
                      "  font-weight: 400;"
                      "  src: url('//cdn.example/eot.eot');"
                      "  src: url('//cdn.example/icon.woff2') format('woff2'),"
                      "       url('//cdn.example/icon.woff') format('woff'),"
                      "       url('//cdn.example/icon.ttf') format('truetype');"
                      "}"
                      "body { font-family: sans-serif; }");
  ASSERT_EQ(sheet.font_faces.size(), 1u);
  const css::FontFaceRule& face = sheet.font_faces[0];
  EXPECT_EQ(face.family, "cos-icon");
  // TTF is preferred over woff/woff2 (always parseable by the bundled
  // FreeType even without brotli).
  EXPECT_EQ(face.src_url, "//cdn.example/icon.ttf");
  EXPECT_EQ(face.weight, 400);
  EXPECT_FALSE(face.italic);
}

// An @font-face without a usable family or src is skipped rather than
// registered.
TEST(CssParserTest, FontFaceWithoutSrcSkipped)
{
  const StyleSheet sheet =
      ParseStyleSheet("@font-face { font-family: broken; } .a { color: red; }");
  EXPECT_TRUE(sheet.font_faces.empty());
  ASSERT_EQ(sheet.rules.size(), 1u); // parsing continues past it
}

TEST(CssParserTest, UnmatchedCloseBraceDoesNotHang)
{
  const StyleSheet sheet = ParseStyleSheet("} .a { color: red; }");
  ASSERT_EQ(sheet.rules.size(), 1u);
  EXPECT_EQ(sheet.rules[0].declarations[0].property, "color");
}

TEST(CssTokenizerTest, BasicTokens)
{
  Tokenizer tokenizer("div.class { color: red; margin: 10px; }");
  const std::vector<CssToken> tokens = tokenizer.Tokenize();
  EXPECT_GE(tokens.size(), 12u);
}

// CSS Syntax §4.3.3/§4.3.4: escaped code points -- \ + 1-6 hex digits
// (optional trailing whitespace) decodes to that code point, \ + any other
// character is the character itself, in both identifiers and strings.
TEST(CssTokenizerTest, EscapeSequencesInNamesAndStrings)
{
  // Hex escape in a name: 0x6f is 'o'; the trailing space belongs to the
  // escape, so "f\\6f o" is the ident "foo".
  Tokenizer ident("f\\6f o");
  const std::vector<CssToken> ident_tokens = ident.Tokenize();
  ASSERT_EQ(ident_tokens.size(), 2u); // ident + the EOF token
  EXPECT_EQ(ident_tokens[0].type, CssTokenType::kIdent);
  EXPECT_EQ(ident_tokens[0].text, "foo");

  // Plain escape: \\* is a literal '*' in the name.
  Tokenizer plain("a\\*b");
  const std::vector<CssToken> plain_tokens = plain.Tokenize();
  ASSERT_EQ(plain_tokens.size(), 2u);
  EXPECT_EQ(plain_tokens[0].text, "a*b");

  // Unicode escape in a string: 0x26 is '&'; the escape consumes its
  // trailing whitespace, and an escaped quote is a literal quote.
  Tokenizer str("\"a\\26 \\\"b\"");
  const std::vector<CssToken> str_tokens = str.Tokenize();
  ASSERT_EQ(str_tokens.size(), 2u);
  EXPECT_EQ(str_tokens[0].type, CssTokenType::kString);
  EXPECT_EQ(str_tokens[0].text, "a&\"b");
}

TEST(CssSerializeTest, StyleRuleRoundTrips)
{
  const StyleSheet sheet = ParseStyleSheet("div{color:red;margin:0 auto;}");
  ASSERT_EQ(sheet.rules.size(), 1u);
  // selectorText serializes the first complex selector.
  EXPECT_EQ(ToString(sheet.rules[0].selectors[0]), "div");
  const std::string text = SerializeStyleRule(sheet.rules[0]);
  // Re-parsing the serialized text preserves the rule structure (idempotent).
  const StyleSheet reparsed = ParseStyleSheet(text);
  ASSERT_EQ(reparsed.rules.size(), 1u);
  EXPECT_EQ(SerializeStyleRule(reparsed.rules[0]), text);
}

TEST(CssSerializeTest, StyleSheetRoundTrips)
{
  const std::string source = "div { color: red; margin: 0 auto; }\n"
                             "p.note#x { font-size: 12px !important; }\n";
  const StyleSheet sheet = ParseStyleSheet(source);
  const std::string text = SerializeStyleSheet(sheet);
  const StyleSheet reparsed = ParseStyleSheet(text);
  EXPECT_EQ(SerializeStyleSheet(reparsed), text);
}

} // namespace
} // namespace neko::css
