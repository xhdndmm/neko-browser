#include "neko/style/style_engine.h"

#include "neko/base/logging.h"
#include "neko/base/string_util.h"
#include "neko/css/color.h"
#include "neko/css/parser.h"
#include "neko/css/selector.h"
#include "neko/css/stylesheet.h"
#include "neko/css/value.h"
#include "neko/dom/query.h"
#include "neko/url/url.h"

#include "gradient_parser.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neko::style {
namespace {
// Upper bound on author-supplied grid repetition counts and span lengths.
// Every mainstream engine bounds these (Blink caps grid line numbers at 1e6)
// because the values are untrusted remote input that directly drive allocation
// and loop counts.  Table row/column spans use the same shape of limit.
constexpr int kMaxGridCount = 1000;

// Clamps a CSS number used as a grid repetition count or span length into
// [0, kMaxGridCount].  NaN maps to 0; anything above the ceiling is clamped
// rather than rejected so the declaration stays usable.  The parameter is
// float because that is the precision `css::CssValue::number` carries;
// widening it to double would trip clang's -Wdouble-promotion (-Werror).
int ClampGridCount(float value)
{
  if (!(value >= 0.0f)) { // also catches NaN
    return 0;
  }
  if (value > static_cast<float>(kMaxGridCount)) {
    return kMaxGridCount;
  }
  return static_cast<int>(value);
}

// Clamps a grid *line* number.  Negative values are legitimate (CSS Grid 1
// 8.3: -1 is the last line, -2 the one before it), so the magnitude is bounded
// rather than the value itself.
int ClampGridLine(float value)
{
  if (!(value == value)) { // NaN
    return 0;
  }
  if (value > static_cast<float>(kMaxGridCount)) {
    return kMaxGridCount;
  }
  if (value < -static_cast<float>(kMaxGridCount)) {
    return -kMaxGridCount;
  }
  return static_cast<int>(value);
}

// HTML user-agent stylesheet (Phase 4 scope).
constexpr std::string_view kUaStylesheet = R"css(
html { display: block; }
head, title, style, script, meta, link, base, template { display: none; }
body { display: block; margin: 8px; }
div, p, section, article, aside, header, footer, nav, main, hgroup,
h1, h2, h3, h4, h5, h6,
address, blockquote, pre, figure, figcaption, form, fieldset, legend, details,
summary, hr, dl, dt, dd, ul, ol, menu, search, dialog { display: block; }
/* <details>/<summary> are block boxes (see the list above).  WHATWG HTML
   §15.5.5 describes the disclosure control as `details > summary:first-of-type
   { display: list-item; list-style-type: disclosure-closed }` (disclosure-open
   when [open]).  This engine has no :first-of-type, no disclosure-* keywords
   and no ::marker box, so the marker is implemented differently (documented in
   the compatibility matrix): layout applies the spec's closed-<details>
   rendering rule (only the first <summary> child renders) and reserves a
   marker gutter on that summary; the paint layer always draws a
   right/down-pointing triangle in it.  Marker customisation is NOT IMPLEMENTED:
   `list-style-type` cannot suppress or restyle it because summary stays
   `display: block` here (its computed list-style-type is the initial `none`,
   which is indistinguishable from an author's explicit `none`). */
table { display: table; }
caption { display: table-caption; text-align: center; }
thead, tbody, tfoot { display: table-row-group; }
tr { display: table-row; }
td, th { display: table-cell; }
td[nowrap], th[nowrap] { white-space: nowrap; }
a, span, em, strong, b, i, u, s, small, sub, sup, code, label,
q, cite, mark, time { display: inline; }
noscript { display: none; }

/* Form controls (HTML §15.3.10 form controls, §15.5 widgets).
   The spec phrases several of these rules with :is(), which this engine's
   selector parser does not implement -- nor :where(); :not() exists but takes
   a single compound selector, not the selector list Selectors 4 allows -- so
   each one is expanded into a comma-separated selector list.  The expansion
   preserves specificity: :is() contributes the specificity of its most
   specific argument, and every expanded complex selector carries exactly that
   much -- e.g. `input:is([type=reset i], [type=button i], [type=submit i])`
   is (0,1,1), and so are the three `input[type=...]` selectors it becomes.
   The attribute selector's case-insensitive flag (`[type=reset i]`) is not
   implemented either, so a control declared as TYPE=RESET does not match;
   that needs value normalisation in the css layer (compatibility matrix).

   Every author declaration beats every UA one (CSS Cascade 5 §6.1); the
   cascade compares the origin/importance rank before specificity, so these
   attribute-selector UA rules -- (0,1,1) -- no longer shadow an author
   `input { ... }` type selector at (0,0,1).  Pinned by the author-override
   regression test in style_test.cpp. */

/* §15.3.1: the hidden state of an <input type=hidden> is display:none.  The
   live spec makes it !important so that an author `input { display: ... }`
   rule cannot resurrect the control; the `i` flag on [type=hidden i] is not
   expressible here (see above). */
input[type="hidden"] { display: none !important; }

/* `<select>` is expected to render as an 'inline-block' box (§15.5, select
   element with native/primitive appearance), and Blink's UA sheet gives
   input/textarea/select/button that same display; without this the two of them
   would fall back to the initial `inline`. */
select, textarea { display: inline-block; }
input, button { display: inline-block; }
input, select, textarea { text-align: initial; }
/* Default widget chrome (WHATWG §15.5): a 1px border, white background and
   2px/4px padding.  These live in the UA sheet so author rules such as
   `border: none` can clear them through the cascade; a hardcoded layout
   default could not tell "not specified" from "explicitly none" and forced
   the border back on (baidu.com's AI search textarea). */
input, select, textarea { border: 1px solid #000; padding: 2px 4px; background-color: #fff; }
input[type="reset"], input[type="button"], input[type="submit"], button {
  text-align: center;
}
input[type="radio"], input[type="checkbox"], input[type="reset"],
input[type="button"], input[type="submit"], input[type="color"],
input[type="search"], select, button { box-sizing: border-box; }
textarea { white-space: pre-wrap; }
/* appearance:auto on a control other than <button> is recorded in the computed
   style but has no effect yet: the paint layer maps auto to a native look for
   <button> only (painter.cpp HasNativeButtonAppearance).  The remaining
   controls' native painting is Wave 2 work. */
input, select, button, textarea { appearance: auto; }
/* `line-height: initial` (i.e. `normal`) stops a form control from inheriting
   an ancestor's line-height.  letter-spacing / word-spacing (also part of this
   spec rule) have no ComputedStyle field and are NOT IMPLEMENTED. */
input, button, textarea { line-height: initial; }
button { padding: 1px 6px; border: 2px solid; }
p { margin-top: 1em; margin-bottom: 1em; }
h1 { font-size: 2em; font-weight: bold; margin-top: 0.67em; margin-bottom: 0.67em; }
h2 { font-size: 1.5em; font-weight: bold; margin-top: 0.83em; margin-bottom: 0.83em; }
h3 { font-size: 1.17em; font-weight: bold; margin-top: 1em; margin-bottom: 1em; }
h4 { font-size: 1em; font-weight: bold; margin-top: 1.33em; margin-bottom: 1.33em; }
h5 { font-size: 0.83em; font-weight: bold; margin-top: 1.67em; margin-bottom: 1.67em; }
h6 { font-size: 0.67em; font-weight: bold; margin-top: 2.33em; margin-bottom: 2.33em; }
ul, ol, menu { margin-top: 1em; margin-bottom: 1em; padding-left: 40px; }
dl { margin-top: 1em; margin-bottom: 1em; }
dd { margin-left: 40px; }
dl dl { margin-top: 0; margin-bottom: 0; }
li { display: list-item; }
ul, menu { list-style-type: disc; }
ol { list-style-type: decimal; }
/* §15.3.7 Lists: nested lists collapse their block margins and non-ordered
   inner lists switch to a circle (depth 2) / square (depth 3) marker.  The
   spec writes these with :is(); expanded here because :is() is not
   implemented (see the form-control note above). */
ul ul, ul ol, ul menu, ol ul, ol ol, ol menu, menu ul, menu ol, menu menu {
  margin-top: 0; margin-bottom: 0;
}
ul ul, ol ul, menu ul, ul menu, ol menu, menu menu { list-style-type: circle; }
ul ul ul, ul ul menu, ul ol ul, ul ol menu, ul menu ul, ul menu menu,
ol ul ul, ol ul menu, ol ol ul, ol ol menu, ol menu ul, ol menu menu,
menu ul ul, menu ul menu, menu ol ul, menu ol menu, menu menu ul, menu menu menu {
  list-style-type: square;
}
/* §15.3.11 / CSS Text: a <pre> is defined by preserving whitespace -- without
   this the declaration the property was implemented but never applied, so every
   <pre> collapsed its newlines and indentation (ASCII art on real pages came out
   as one long line).  The margins are the browser defaults. */
pre { font-family: monospace; white-space: pre; margin-top: 1em; margin-bottom: 1em; }
/* <center> generates a block. Its alignment hint is handled along with
   the align attribute, since it also positions descendant blocks. */
center { display: block; }
code { font-family: monospace; }
b, strong { font-weight: bold; }
i, em { font-style: italic; }
a { color: blue; text-decoration: underline; }
/* §15.3.4 Text-level semantics (WHATWG HTML rendering).  ins/u are
   underlined, del/s/strike are struck through, and an abbr with a title
   gets a dotted underline.  The dotted style is modelled by
   text-decoration-style (see ComputedStyle::text_decoration_style); the
   other §15.3.4 rules (mark, sub/sup, q quotes, cite/dfn/var/kbd/samp
   fonts, ...) are outside this batch. */
ins, u { text-decoration: underline; }
del, s, strike { text-decoration: line-through; }
abbr[title], acronym[title] { text-decoration: dotted underline; }
/* §15.3.3 Flow content: <dialog> is a block box, but hidden until opened.
   The spec's dialog rule also sets `height: fit-content` (NOT IMPLEMENTED as
   a keyword; height:auto already sizes the box to its content, which is the
   same used value for a block dialog) and the :modal / ::backdrop
   presentation of showModal() is NOT IMPLEMENTED.  The spec's inset-inline-
   start/end: 0 are written as the physical left/right: 0 they resolve to in
   horizontal-tb writing mode.  background-color uses white instead of the
   Canvas system colour (system colours are not implemented). */
dialog { position: absolute; left: 0; right: 0; width: fit-content; margin: auto;
         border: solid; padding: 1em; background-color: white; color: black; }
dialog:not([open]) { display: none; }
/* §15.5.14 / §15.5.15: <progress> and <meter> render as bars.  The engine
   has no platform widget appearance, so the UA sheet gives them an
   inline-block replaced box (the layout engine treats both as replaced
   elements: their fallback children are not rendered) and the paint layer
   draws the bar into the content box.  10em x 1em is this engine's chosen
   native size; the spec leaves the exact presentation to the UA. */
progress, meter { display: inline-block; width: 10em; height: 1em; }
/* §15.3.11.  The spec's hr is a 1px inset border whose colour comes from
   `color: gray` through currentColor.  Neither the inset border style nor
   currentColor for border-color is implemented, so the same *used* values are
   spelled out with a solid border and an explicit colour; inset/double/groove/
   ridge/outset border styles and currentColor are NOT IMPLEMENTED. */
hr { color: gray; border: 1px solid; border-color: gray; margin-block: 0.5em;
     margin-inline: auto; overflow: hidden; }
/* §15.3.12.  The spec's `border: groove 2px ThreeDFace` cannot be expressed:
   BorderStyle has no groove, and ThreeDFace (a system colour) is not in the
   named-colour table, so that border would fall back to black anyway.  The
   width and the box model are the spec's; the style and colour deviate.
   `min-inline-size: min-content` is NOT IMPLEMENTED either (min-width accepts
   only lengths/percentages, so the declaration would be silently dropped).
   The spec also expects legend[align=...] { justify-self: ... }, which needs
   the align content-distribution the legend box does not have yet. */
fieldset { margin-inline: 2px; border: 2px solid;
           padding-block: 0.35em 0.625em; padding-inline: 0.75em; }
legend { padding-inline: 2px; }
)css";

constexpr unsigned kInlineSpecificityA = 1000000;

// Synthetic specificity for inline styles (higher than any selector can
// reach, per CSS cascade rules).
constexpr css::Specificity kInlineSpecificity = {kInlineSpecificityA, 0, 0};

// Splits a value on whitespace.
std::vector<std::string> SplitWhitespace(std::string_view value)
{
  std::vector<std::string> parts;
  std::size_t i = 0;
  while (i < value.size()) {
    while (i < value.size() && (value[i] == ' ' || value[i] == '\t')) {
      ++i;
    }
    const std::size_t start = i;
    while (i < value.size() && value[i] != ' ' && value[i] != '\t') {
      ++i;
    }
    if (i > start) {
      parts.emplace_back(value.substr(start, i - start));
    }
  }
  return parts;
}

// Splits |value| on top-level commas: commas inside a function
// ("rgba(0, 0, 0, .1)") stay part of their argument.
std::vector<std::string_view> SplitTopLevelCommas(std::string_view value)
{
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  int depth = 0;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (c == '(') {
      ++depth;
    } else if (c == ')' && depth > 0) {
      --depth;
    } else if (c == ',' && depth == 0) {
      parts.push_back(value.substr(start, i - start));
      start = i + 1;
    }
  }
  parts.push_back(value.substr(start));
  return parts;
}

// Splits on whitespace outside parentheses and quotes, so
// "0 2px 10px rgba(0, 0, 0, .1)" yields four tokens rather than seven and
// "\"Times New Roman\", serif" stays one family-list token.
std::vector<std::string_view> SplitWhitespaceTopLevel(std::string_view value)
{
  std::vector<std::string_view> parts;
  std::size_t i = 0;
  while (i < value.size()) {
    while (i < value.size() && (value[i] == ' ' || value[i] == '\t')) {
      ++i;
    }
    const std::size_t start = i;
    int depth = 0;
    char quote = 0;
    while (i < value.size()) {
      const char c = value[i];
      if (quote != 0) {
        if (c == quote) {
          quote = 0;
        }
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '(') {
        ++depth;
      } else if (c == ')' && depth > 0) {
        --depth;
      } else if (depth == 0 && (c == ' ' || c == '\t')) {
        break;
      }
      ++i;
    }
    if (i > start) {
      parts.push_back(value.substr(start, i - start));
    }
  }
  return parts;
}

// Maps a declaration to the physical (property, value) pairs it contributes
// to.  CSS Logical Properties (CSS Logical Properties 1) are translated to
// their physical equivalents; inline/block two-axis shorthands expand into
// both sides.  place-items collapses to align-items (the inline axis is not
// implemented).  Everything else passes through unchanged.
std::vector<std::pair<std::string, std::string>> NormalizeDeclaration(const css::Declaration& decl)
{
  const std::string& p = decl.property;
  if (p == "inline-size")
    return {{"width", decl.value}};
  if (p == "block-size")
    return {{"height", decl.value}};
  if (p == "min-inline-size")
    return {{"min-width", decl.value}};
  if (p == "max-inline-size")
    return {{"max-width", decl.value}};
  if (p == "min-block-size")
    return {{"min-height", decl.value}};
  if (p == "max-block-size")
    return {{"max-height", decl.value}};
  if (p == "margin-inline-start")
    return {{"margin-left", decl.value}};
  if (p == "margin-inline-end")
    return {{"margin-right", decl.value}};
  if (p == "margin-block-start")
    return {{"margin-top", decl.value}};
  if (p == "margin-block-end")
    return {{"margin-bottom", decl.value}};
  if (p == "padding-inline-start")
    return {{"padding-left", decl.value}};
  if (p == "padding-inline-end")
    return {{"padding-right", decl.value}};
  if (p == "padding-block-start")
    return {{"padding-top", decl.value}};
  if (p == "padding-block-end")
    return {{"padding-bottom", decl.value}};
  if (p == "border-block-start")
    return {{"border-top", decl.value}};
  if (p == "border-block-end")
    return {{"border-bottom", decl.value}};
  if (p == "border-inline-start")
    return {{"border-left", decl.value}};
  if (p == "border-inline-end")
    return {{"border-right", decl.value}};
  if (p == "list-style") {
    // Shorthand -> longhand, so the cascade compares it with the UA sheet's
    // `ul { list-style-type: disc }` by origin/specificity like any other
    // declaration.  Only the marker type is modelled (`inside`/`outside` and
    // the image component are ignored); `none` suppresses the marker.
    static constexpr std::string_view kTypes[] = {"none",
                                                  "disc",
                                                  "circle",
                                                  "square",
                                                  "decimal",
                                                  "lower-alpha",
                                                  "lower-latin",
                                                  "upper-alpha",
                                                  "upper-latin",
                                                  "lower-roman",
                                                  "upper-roman"};
    for (const std::string& token : SplitWhitespace(decl.value)) {
      for (const std::string_view type : kTypes) {
        if (token == type) {
          return {{"list-style-type", token}};
        }
      }
    }
    return {};
  }
  if (p == "place-items") {
    // The inline (justify) value is not implemented; keep align-items only.
    const std::vector<std::string> parts = SplitWhitespace(decl.value);
    return {{"align-items", parts.empty() ? "" : parts[0]}};
  }
  if (p == "font") {
    // font shorthand (CSS Fonts 4 §6):
    //   [ style || variant || weight || stretch ]? size [/ line-height]? family#
    // Expanded into the longhands this engine models so the cascade compares
    // each of them at the shorthand's own priority (the shorthand also
    // *resets* every longhand it covers).  A shorthand that omits line-height
    // does not reset an earlier line-height here (documented limitation).
    const std::string lower = base::ToLower(std::string(base::Trim(decl.value)));
    if (lower == "inherit" || lower == "initial" || lower == "unset" || lower == "revert") {
      return {{"font-style", lower},
              {"font-weight", lower},
              {"font-size", lower},
              {"line-height", lower},
              {"font-family", lower}};
    }
    const std::vector<std::string_view> tokens = SplitWhitespaceTopLevel(decl.value);
    std::string font_style = "normal";
    std::string font_weight = "normal";
    std::string size;
    std::string line_height;
    std::string family;
    std::size_t i = 0;
    for (; i < tokens.size(); ++i) {
      const std::string token = base::ToLower(std::string(tokens[i]));
      if (token == "italic" || token == "oblique") {
        font_style = token;
        continue;
      }
      if (token == "normal" || token == "small-caps") {
        continue; // style/variant/weight keyword: font-variant is not modelled
      }
      if (token == "bold" || token == "bolder" || token == "lighter" ||
          (token.size() == 3 && token[0] >= '1' && token[0] <= '9' && token[1] == '0' &&
           token[2] == '0')) {
        font_weight = token;
        continue;
      }
      if (token == "condensed" || token == "expanded" || token == "semi-condensed" ||
          token == "semi-expanded" || token == "extra-condensed" || token == "extra-expanded" ||
          token == "ultra-condensed" || token == "ultra-expanded") {
        continue; // font-stretch is not modelled
      }
      // The first remaining token is the size, optionally with /line-height.
      std::string_view rest = tokens[i];
      const std::size_t slash = rest.find('/');
      if (slash != std::string_view::npos) {
        size = std::string(rest.substr(0, slash));
        line_height = std::string(rest.substr(slash + 1));
      } else {
        size = std::string(rest);
        if (i + 1 < tokens.size() && tokens[i + 1] == "/") {
          i += 2;
          if (i < tokens.size()) {
            line_height = std::string(tokens[i]);
          }
        } else if (i + 1 < tokens.size() && tokens[i + 1][0] == '/') {
          ++i;
          line_height = std::string(tokens[i].substr(1));
        }
      }
      ++i;
      break;
    }
    for (; i < tokens.size(); ++i) {
      if (!family.empty()) {
        family += ' ';
      }
      family += std::string(tokens[i]);
    }
    if (size.empty() || family.empty()) {
      return {}; // invalid (or a system font keyword, which is not modelled)
    }
    std::vector<std::pair<std::string, std::string>> expanded;
    expanded.emplace_back("font-style", font_style);
    expanded.emplace_back("font-weight", font_weight);
    expanded.emplace_back("font-size", size);
    if (!line_height.empty()) {
      expanded.emplace_back("line-height", line_height);
    }
    expanded.emplace_back("font-family", family);
    return expanded;
  }
  // Two-axis shorthands: one value applies to both axes; two values are
  // start/end (inline) or block-start/block-end (block) — i.e. left/right or
  // top/bottom in a horizontal LTR writing mode.
  auto two_axis = [&](const char* first, const char* second) {
    const std::vector<std::string> parts = SplitWhitespace(decl.value);
    if (parts.size() >= 2) {
      return std::vector<std::pair<std::string, std::string>>{{first, parts[0]},
                                                              {second, parts[1]}};
    }
    const std::string value = parts.empty() ? std::string() : parts[0];
    return std::vector<std::pair<std::string, std::string>>{{first, value}, {second, value}};
  };
  if (p == "margin-inline")
    return two_axis("margin-left", "margin-right");
  if (p == "margin-block")
    return two_axis("margin-top", "margin-bottom");
  if (p == "padding-inline")
    return two_axis("padding-left", "padding-right");
  if (p == "padding-block")
    return two_axis("padding-top", "padding-bottom");
  return {{p, decl.value}};
}

// Substitutes var(--name[, fallback]) references in a value using
// |custom_properties| (CSS Custom Properties for Cascading Variables Level 1
// §3.1).  Returns nullopt when a var() reference cannot be resolved and has
// no fallback — per spec the declaration is then invalid at computed-value
// time (treated as unset).  Nested var() inside a fallback is not supported
// (documented limitation).
std::optional<std::string> ResolveVars(const std::string& value,
                                       const CustomProperties& custom_properties)
{
  std::string out;
  out.reserve(value.size());
  std::size_t pos = 0;
  while (pos < value.size()) {
    const std::size_t start = value.find("var(", pos);
    if (start == std::string::npos) {
      out.append(value, pos, std::string::npos);
      break;
    }
    out.append(value, pos, start - pos);
    const std::size_t close = value.find(')', start + 4);
    if (close == std::string::npos) {
      return std::nullopt;
    }
    const std::string body = value.substr(start + 4, close - start - 4);
    const std::size_t comma = body.find(',');
    const std::string name = std::string(neko::base::Trim(body.substr(0, comma)));
    const std::string* found = custom_properties.Find(name);
    if (found != nullptr) {
      out += *found;
    } else if (comma != std::string::npos) {
      out += std::string(neko::base::Trim(body.substr(comma + 1)));
    } else {
      return std::nullopt;
    }
    pos = close + 1;
  }
  return out;
}

// Context for resolving a CSS length: font-relative (em/rem) and viewport-
// relative (vw/vh/vmin/vmax) units resolve here. The defaults apply before
// the renderer supplies the first CSS viewport.
struct SizeContext
{
  float font_size = 16;
  float root_font_size = 16;
  float viewport_width = 800;
  float viewport_height = 600;
};

// Defined after CalcParser; used by ParseAtom for nested min()/max()/clamp().
std::optional<std::vector<CalcTerm>> ParseCalcArguments(std::string_view text,
                                                        const SizeContext& ctx);

// A tiny recursive-descent parser for calc() expressions, which are linear
// combinations of lengths and percentages:
//   <sum>     := <product> (('+' | '-') <product>)*
//   <product> := <atom> (('*' | '/') <atom>)*
//   <atom>    := number[unit] | '(' <sum> ')'
//              | min(<sum>#) | max(<sum>#) | clamp(<sum>, <sum>, <sum>)
//   unit      := px | em | rem | % | vw | vh | vmin | vmax | (none)
// Multiplication and division follow CSS Values and Units 4 §10.5: for `*` at
// least one operand must be a pure number, for `/` the right operand must be a
// pure number (and nonzero).  A number scales the other operand's px and
// percent components; number * number yields a number.
struct CalcParser
{
  std::string_view s;
  std::size_t i = 0;
  const SizeContext& ctx;

  explicit CalcParser(std::string_view text, const SizeContext& c) : s(text), ctx(c) {}

  void SkipWs()
  {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
      ++i;
    }
  }

  bool IsDigit(char c) const
  {
    return c >= '0' && c <= '9';
  }

  static CalcTerm Scaled(const CalcTerm& term, float factor)
  {
    CalcTerm out = term;
    out.offset *= factor;
    out.percent *= factor;
    return out; // is_number is preserved: number * number is a number
  }

  std::optional<CalcTerm> ParseProduct()
  {
    const std::optional<CalcTerm> first = ParseAtom();
    if (!first.has_value()) {
      return std::nullopt;
    }
    CalcTerm acc = first.value();
    for (;;) {
      SkipWs();
      if (i >= s.size() || (s[i] != '*' && s[i] != '/')) {
        break;
      }
      const char op = s[i];
      ++i;
      const std::optional<CalcTerm> rhs = ParseAtom();
      if (!rhs.has_value()) {
        return std::nullopt;
      }
      if (op == '*') {
        if (acc.is_number) {
          // number * <length/percentage/number>: scale the right operand.
          const float factor = acc.offset;
          acc = Scaled(rhs.value(), factor);
        } else if (rhs->is_number) {
          acc = Scaled(acc, rhs->offset);
        } else {
          return std::nullopt; // length * length is invalid
        }
      } else {
        if (!rhs->is_number || rhs->offset == 0.0f) {
          return std::nullopt; // only division by a nonzero number is valid
        }
        acc = Scaled(acc, 1.0f / rhs->offset);
      }
    }
    return acc;
  }

  std::optional<CalcTerm> ParseSum()
  {
    SkipWs();
    const std::optional<CalcTerm> first = ParseProduct();
    if (!first.has_value()) {
      return std::nullopt;
    }
    CalcTerm acc = first.value();
    for (;;) {
      SkipWs();
      if (i >= s.size()) {
        break;
      }
      const char op = s[i];
      if (op != '+' && op != '-') {
        break;
      }
      ++i;
      const std::optional<CalcTerm> rhs = ParseProduct();
      if (!rhs.has_value()) {
        return std::nullopt;
      }
      if (op == '+') {
        acc.offset += rhs->offset;
        acc.percent += rhs->percent;
      } else {
        acc.offset -= rhs->offset;
        acc.percent -= rhs->percent;
      }
      // A sum stays a pure number only while every operand is one.
      acc.is_number = acc.is_number && rhs->is_number;
    }
    return acc;
  }

  std::optional<CalcTerm> ParseAtom()
  {
    SkipWs();
    // An optional "calc" keyword: "calc(expr)" is equivalent to "(expr)" and
    // appears when min()/max()/clamp() arguments are themselves calc() calls.
    if (i + 4 <= s.size()) {
      const char a = s[i];
      const char b = s[i + 1];
      const char c = s[i + 2];
      const char d = s[i + 3];
      if ((a == 'c' || a == 'C') && (b == 'a' || b == 'A') && (c == 'l' || c == 'L') &&
          (d == 'c' || d == 'C') && i + 4 < s.size() && s[i + 4] == '(') {
        i += 4;
      }
    }
    if (i < s.size() && s[i] == '(') {
      ++i;
      const std::optional<CalcTerm> inner = ParseSum();
      SkipWs();
      if (!inner.has_value() || i >= s.size() || s[i] != ')') {
        return std::nullopt;
      }
      ++i;
      return inner;
    }
    // Nested min()/max()/clamp() (CSS Values 4 §10.6), e.g. Baidu's
    // min(151px, max(calc(27vh - 123px), 79px)).  CalcTerm holds a single
    // linear term, so the extremum can be folded here only when every
    // argument is a plain length; a percentage argument needs the
    // containing block and is left unsupported (the whole declaration is
    // then dropped, as before).
    const auto function_name = [&](const char* name) {
      std::size_t n = 0;
      while (name[n] != '\0') {
        if (i + n >= s.size() || std::tolower(static_cast<unsigned char>(s[i + n])) != name[n]) {
          return false;
        }
        ++n;
      }
      return i + n < s.size() && s[i + n] == '(';
    };
    const bool is_min = function_name("min");
    const bool is_max = !is_min && function_name("max");
    const bool is_clamp = !is_min && !is_max && function_name("clamp");
    if (is_min || is_max || is_clamp) {
      i += is_clamp ? 5 : 3; // at '('
      int depth = 0;
      std::size_t close = std::string_view::npos;
      for (std::size_t p = i; p < s.size(); ++p) {
        if (s[p] == '(') {
          ++depth;
        } else if (s[p] == ')' && --depth == 0) {
          close = p;
          break;
        }
      }
      if (close == std::string_view::npos) {
        return std::nullopt;
      }
      const std::optional<std::vector<CalcTerm>> args =
          ParseCalcArguments(s.substr(i + 1, close - i - 1), ctx);
      if (!args.has_value() || args->empty()) {
        return std::nullopt;
      }
      i = close + 1;
      bool all_numbers = true;
      for (const CalcTerm& t : *args) {
        if (t.percent != 0) {
          return std::nullopt;
        }
        all_numbers = all_numbers && t.is_number;
      }
      CalcTerm out;
      out.is_number = all_numbers;
      if (is_clamp) {
        if (args->size() != 3) {
          return std::nullopt;
        }
        out.offset = std::max((*args)[0].offset, std::min((*args)[1].offset, (*args)[2].offset));
      } else {
        out.offset = (*args)[0].offset;
        for (std::size_t k = 1; k < args->size(); ++k) {
          out.offset = is_max ? std::max(out.offset, (*args)[k].offset)
                              : std::min(out.offset, (*args)[k].offset);
        }
      }
      return out;
    }
    return ParseNumber();
  }

  std::optional<CalcTerm> ParseNumber()
  {
    SkipWs();
    const std::size_t start = i;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
      ++i;
    }
    bool digits = false;
    while (i < s.size() && IsDigit(s[i])) {
      digits = true;
      ++i;
    }
    if (i < s.size() && s[i] == '.') {
      ++i;
      while (i < s.size() && IsDigit(s[i])) {
        digits = true;
        ++i;
      }
    }
    if (!digits) {
      return std::nullopt;
    }
    const float number = std::strtof(std::string(s.substr(start, i - start)).c_str(), nullptr);
    const std::size_t unit_start = i;
    while (i < s.size() &&
           (s[i] == '%' || (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z'))) {
      ++i;
    }
    std::string unit(s.substr(unit_start, i - unit_start));
    for (char& c : unit) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    CalcTerm term;
    if (unit == "%") {
      term.percent = number;
    } else if (const auto pixels = css::AbsoluteLengthInPixels(number, unit)) {
      term.offset = *pixels;
    } else if (unit == "em") {
      term.offset = number * ctx.font_size;
    } else if (unit == "rem") {
      term.offset = number * ctx.root_font_size;
    } else if (unit == "vw") {
      term.offset = number * ctx.viewport_width / 100.0f;
    } else if (unit == "vh") {
      term.offset = number * ctx.viewport_height / 100.0f;
    } else if (unit == "vmin") {
      term.offset = number * std::min(ctx.viewport_width, ctx.viewport_height) / 100.0f;
    } else if (unit == "vmax") {
      term.offset = number * std::max(ctx.viewport_width, ctx.viewport_height) / 100.0f;
    } else if (unit.empty()) {
      term.offset = number; // unitless (valid inside calc for 0 etc.)
      term.is_number = true;
    } else {
      return std::nullopt; // unknown unit
    }
    return term;
  }
};

// Parses the comma-separated arguments of min()/max()/clamp(), each of which
// is a calc expression.  Commas inside parentheses do not split.
std::optional<std::vector<CalcTerm>> ParseCalcArguments(std::string_view text,
                                                        const SizeContext& ctx)
{
  std::vector<std::string_view> parts;
  std::size_t begin = 0;
  int depth = 0;
  for (std::size_t pos = 0; pos < text.size(); ++pos) {
    const char c = text[pos];
    if (c == '(') {
      ++depth;
    } else if (c == ')') {
      if (depth > 0) {
        --depth;
      }
    } else if (c == ',' && depth == 0) {
      parts.push_back(text.substr(begin, pos - begin));
      begin = pos + 1;
    }
  }
  parts.push_back(text.substr(begin));
  std::vector<CalcTerm> args;
  args.reserve(parts.size());
  for (const std::string_view part : parts) {
    CalcParser parser(part, ctx);
    const std::optional<CalcTerm> term = parser.ParseSum();
    parser.SkipWs();
    if (!term.has_value() || parser.i != part.size()) {
      return std::nullopt;
    }
    args.push_back(term.value());
  }
  return args;
}

// Parses calc(...)/min(...)/max(...)/clamp(...) into a SizeSpec whose
// resolution against the containing block happens at layout time.  Returns
// nullopt when the expression cannot be parsed.
std::optional<SizeSpec> ParseMathFunction(const std::string& text, const SizeContext& ctx)
{
  const std::string lower = neko::base::ToLower(text);
  const bool is_calc = lower.rfind("calc(", 0) == 0;
  const bool is_min = lower.rfind("min(", 0) == 0;
  const bool is_max = lower.rfind("max(", 0) == 0;
  const bool is_clamp = lower.rfind("clamp(", 0) == 0;
  if (!is_calc && !is_min && !is_max && !is_clamp) {
    return std::nullopt;
  }
  const std::size_t open = text.find('(');
  const std::size_t close = text.rfind(')');
  if (open == std::string::npos || close == std::string::npos || close < open) {
    return std::nullopt;
  }
  const std::string_view inner(text.data() + open + 1, close - open - 1);

  if (is_calc) {
    CalcParser parser(inner, ctx);
    const std::optional<CalcTerm> term = parser.ParseSum();
    parser.SkipWs();
    if (!term.has_value() || parser.i != inner.size()) {
      return std::nullopt;
    }
    SizeSpec spec;
    spec.is_calc = true;
    spec.calc = term.value();
    return spec;
  }
  const std::optional<std::vector<CalcTerm>> args = ParseCalcArguments(inner, ctx);
  if (!args.has_value()) {
    return std::nullopt;
  }
  if (is_clamp) {
    if (args->size() != 3) {
      return std::nullopt;
    }
    SizeSpec spec;
    spec.is_clamp = true;
    spec.extremum_args = args.value();
    return spec;
  }
  if (args->size() < 2) {
    return std::nullopt;
  }
  SizeSpec spec;
  spec.is_extremum = true;
  spec.extremum_is_max = is_max;
  spec.extremum_args = args.value();
  return spec;
}

// Resolves a SizeSpec to an absolute length against a containing value.
// Percentages resolve against |containing|; calc()/min()/max()/clamp()
// combinations resolve against it too.  Used where a resolved px value is
// needed at style time (e.g. font-size, where percentages are relative to the
// inherited size).
float ResolveSpec(const SizeSpec& spec, float containing)
{
  if (spec.fit_content) {
    // fit-content is resolved by layout (needs the content's intrinsic
    // widths); numeric consumers only see zero, and guarded paths never call
    // this for such a spec.
    return 0;
  }
  if (spec.is_clamp) {
    const auto resolve = [&](const CalcTerm& t) {
      return containing * t.percent / 100.0f + t.offset;
    };
    if (spec.extremum_args.size() != 3) {
      return 0;
    }
    return std::max(resolve(spec.extremum_args[0]),
                    std::min(resolve(spec.extremum_args[1]), resolve(spec.extremum_args[2])));
  }
  if (spec.is_extremum) {
    float best = 0;
    for (std::size_t i = 0; i < spec.extremum_args.size(); ++i) {
      const float v =
          containing * spec.extremum_args[i].percent / 100.0f + spec.extremum_args[i].offset;
      if (i == 0) {
        best = v;
      } else if (spec.extremum_is_max) {
        best = std::max(best, v);
      } else {
        best = std::min(best, v);
      }
    }
    return best;
  }
  if (spec.is_calc) {
    return containing * spec.calc.percent / 100.0f + spec.calc.offset;
  }
  if (spec.percent) {
    return containing * spec.value / 100.0f;
  }
  return spec.value;
}

// Parses a single value into a SizeSpec (resolving em/rem against font sizes
// and vw/vh against the viewport; calc()/min()/max()/clamp() are kept for
// layout-time resolution).  |allow_fit_content| admits the `fit-content`
// keyword (width only; the `<width>` production of CSS Sizing 3 accepts it).
std::optional<SizeSpec> ParseSize(const std::string& text,
                                  const SizeContext& ctx,
                                  bool allow_fit_content = false)
{
  if (allow_fit_content && base::ToLower(std::string(base::Trim(text))) == "fit-content") {
    SizeSpec spec;
    spec.fit_content = true;
    return spec;
  }
  if (const std::optional<SizeSpec> math = ParseMathFunction(text, ctx)) {
    return math;
  }
  const css::CssValue value = css::ParseCssValue(text);
  if (value.type != css::CssValue::Type::kLength && value.type != css::CssValue::Type::kNumber) {
    return std::nullopt;
  }
  SizeSpec spec;
  if (value.is_percent) {
    spec.value = value.value;
    spec.percent = true;
    return spec;
  }
  if (value.unit == "em") {
    spec.value = value.value * ctx.font_size;
  } else if (value.unit == "rem") {
    spec.value = value.value * ctx.root_font_size;
  } else if (value.unit == "vw") {
    spec.value = value.value * ctx.viewport_width / 100.0f;
  } else if (value.unit == "vh") {
    spec.value = value.value * ctx.viewport_height / 100.0f;
  } else if (value.unit == "vmin") {
    spec.value = value.value * std::min(ctx.viewport_width, ctx.viewport_height) / 100.0f;
  } else if (value.unit == "vmax") {
    spec.value = value.value * std::max(ctx.viewport_width, ctx.viewport_height) / 100.0f;
  } else {
    spec.value = value.value;
  }
  return spec;
}

// Applies a 1-4 value shorthand to the four sides.
void ApplyBoxShorthand(const std::string& value,
                       const SizeContext& ctx,
                       std::array<SizeSpec, 4>& sides)
{
  const std::vector<std::string> parts = SplitWhitespace(value);
  auto parse = [&](const std::string& text) -> SizeSpec {
    if (const std::optional<SizeSpec> spec = ParseSize(text, ctx)) {
      return spec.value();
    }
    return SizeSpec{};
  };
  switch (parts.size()) {
  case 1:
    sides = {parse(parts[0]), parse(parts[0]), parse(parts[0]), parse(parts[0])};
    break;
  case 2:
    sides = {parse(parts[0]), parse(parts[1]), parse(parts[0]), parse(parts[1])};
    break;
  case 3:
    sides = {parse(parts[0]), parse(parts[1]), parse(parts[2]), parse(parts[1])};
    break;
  default:
    if (parts.size() >= 4) {
      sides = {parse(parts[0]), parse(parts[1]), parse(parts[2]), parse(parts[3])};
    }
    break;
  }
}

// Margin shorthand ("margin: <top> <right> <bottom> <left>" with the usual
// 1-4 value rules).  Each token may be a length/percentage or "auto"; the
// per-side auto flags mirror the resolved sizes.
void ApplyMarginShorthand(const std::string& value,
                          const SizeContext& ctx,
                          std::array<SizeSpec, 4>& sides,
                          std::array<bool, 4>& auto_flags)
{
  const std::vector<std::string> parts = SplitWhitespace(value);
  auto parse = [&](const std::string& text, SizeSpec& out, bool& is_auto) {
    const css::CssValue v = css::ParseCssValue(text);
    if (v.type == css::CssValue::Type::kKeyword && v.text == "auto") {
      out = SizeSpec{};
      is_auto = true;
      return;
    }
    is_auto = false;
    if (const std::optional<SizeSpec> spec = ParseSize(text, ctx)) {
      out = spec.value();
    } else {
      out = SizeSpec{};
    }
  };
  auto set1 = [&](SizeSpec& s, bool& a) { parse(parts[0], s, a); };
  auto set2 = [&](SizeSpec& s, bool& a) { parse(parts.size() >= 2 ? parts[1] : parts[0], s, a); };
  auto set3 = [&](SizeSpec& s, bool& a) { parse(parts.size() >= 3 ? parts[2] : parts[0], s, a); };
  auto set4 = [&](SizeSpec& s, bool& a) {
    parse(parts.size() >= 4 ? parts[3] : (parts.size() == 2 ? parts[1] : parts[0]), s, a);
  };
  switch (parts.size()) {
  case 1:
    set1(sides[0], auto_flags[0]);
    set1(sides[1], auto_flags[1]);
    set1(sides[2], auto_flags[2]);
    set1(sides[3], auto_flags[3]);
    break;
  case 2:
    set1(sides[0], auto_flags[0]);
    set2(sides[1], auto_flags[1]);
    set1(sides[2], auto_flags[2]);
    set2(sides[3], auto_flags[3]);
    break;
  case 3:
    set1(sides[0], auto_flags[0]);
    set2(sides[1], auto_flags[1]);
    set3(sides[2], auto_flags[2]);
    set2(sides[3], auto_flags[3]);
    break;
  default:
    if (parts.size() >= 4) {
      set1(sides[0], auto_flags[0]);
      set2(sides[1], auto_flags[1]);
      set3(sides[2], auto_flags[2]);
      set4(sides[3], auto_flags[3]);
    }
    break;
  }
}

// Extracts width/color/style from a border value ("1px solid #000").
void ParseBorderValue(const std::string& value,
                      const SizeContext& ctx,
                      float& width,
                      std::optional<css::Color>& color,
                      BorderStyle& style)
{
  bool has_width = false;
  for (const std::string& part : SplitWhitespace(value)) {
    if (const std::optional<css::Color> c = css::ParseColor(part)) {
      color = c;
      continue;
    }
    const css::CssValue parsed = css::ParseCssValue(part);
    if (parsed.type == css::CssValue::Type::kLength ||
        parsed.type == css::CssValue::Type::kNumber) {
      if (const std::optional<SizeSpec> spec = ParseSize(part, ctx)) {
        width = spec.value().value;
        has_width = true;
      }
      continue;
    }
    if (parsed.type == css::CssValue::Type::kKeyword) {
      if (parsed.text == "solid") {
        style = BorderStyle::kSolid;
      } else if (parsed.text == "dashed") {
        style = BorderStyle::kDashed;
      } else if (parsed.text == "dotted") {
        style = BorderStyle::kDotted;
      } else if (parsed.text == "none") {
        style = BorderStyle::kNone;
      } else if (parsed.text == "thin") {
        width = 1;
        has_width = true;
      } else if (parsed.text == "medium") {
        width = 3;
        has_width = true;
      } else if (parsed.text == "thick") {
        width = 5;
        has_width = true;
      }
    }
  }
  // `border: solid` keeps the initial width, i.e. medium (CSS Backgrounds 3
  // §4.2).  Treating the omitted width as 0 silently erased such borders.
  if (!has_width && style != BorderStyle::kNone) {
    width = 3;
  }
}

// ---------------------------------------------------------------------------
// Grid track / placement parsing (CSS Grid Layout 1).
// ---------------------------------------------------------------------------

// Splits a track list into comma- or whitespace-separated tokens while
// keeping "repeat(...)" and "[...]" line-name lists intact (commas and
// spaces inside them must not split).
std::vector<std::string> SplitGridList(std::string_view text)
{
  std::vector<std::string> parts;
  std::size_t i = 0;
  int paren_depth = 0;
  int bracket_depth = 0;
  std::string current;
  while (i < text.size()) {
    const char c = text[i];
    if (c == '(') {
      ++paren_depth;
    } else if (c == ')' && paren_depth > 0) {
      --paren_depth;
    } else if (c == '[') {
      ++bracket_depth;
    } else if (c == ']' && bracket_depth > 0) {
      --bracket_depth;
    }
    if (c == '(' || c == ')' || c == '[' || c == ']') {
      current.push_back(c);
      ++i;
      continue;
    }
    if (paren_depth == 0 && bracket_depth == 0 && (c == ',' || c == ' ' || c == '\t')) {
      if (!current.empty()) {
        parts.push_back(current);
        current.clear();
      }
    } else {
      current.push_back(c);
    }
    ++i;
  }
  if (!current.empty()) {
    parts.push_back(current);
  }
  return parts;
}

// A parsed grid track list: the tracks plus the named lines on both sides of
// every track (lines.size() == tracks.size() + 1).
struct ParsedGridTrackList
{
  std::vector<GridTrack> tracks;
  std::vector<std::vector<std::string>> lines;
};

// Top-level comma position (guarded against nested parentheses), or npos.
std::size_t FindTopLevelComma(const std::string& text)
{
  int depth = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '(') {
      ++depth;
    } else if (text[i] == ')' && depth > 0) {
      --depth;
    } else if (text[i] == ',' && depth == 0) {
      return i;
    }
  }
  return std::string::npos;
}

// Appends the names inside a "[a b]" token to |line| (case preserved).
void AppendLineNames(const std::string& token, std::vector<std::string>& line)
{
  const std::string inner = std::string(neko::base::Trim(token.substr(1, token.size() - 2)));
  for (const std::string& name : SplitWhitespace(inner)) {
    line.push_back(name);
  }
}

// A custom-ident for grid placement: a single word that is not a number and
// not a keyword reserved in placement ("auto"/"span").  Case is preserved.
std::optional<std::string> ParseGridIdent(const std::string& text)
{
  const std::string trimmed = std::string(neko::base::Trim(text));
  if (trimmed.empty() || trimmed.find(' ') != std::string::npos) {
    return std::nullopt;
  }
  const css::CssValue v = css::ParseCssValue(trimmed);
  if (v.type == css::CssValue::Type::kNumber) {
    return std::nullopt;
  }
  const std::string lower = neko::base::ToLower(trimmed);
  if (lower == "auto" || lower == "span" || lower == "none") {
    return std::nullopt;
  }
  return trimmed;
}

// Parses one grid track size token: "100px", "25%", "1fr", "auto",
// "min-content", "max-content", "minmax(min, max)".  Unknown input parses as
// an auto track (permissive).
GridTrack ParseGridTrackSize(const std::string& token, const SizeContext& ctx)
{
  const std::string lower = neko::base::ToLower(token);
  GridTrack track;
  if (lower == "auto") {
    return track; // kAuto
  }
  if (lower == "min-content") {
    track.kind = GridTrack::Kind::kMinContent;
    return track;
  }
  if (lower == "max-content") {
    track.kind = GridTrack::Kind::kMaxContent;
    return track;
  }
  // minmax(min, max)
  if (lower.compare(0, 7, "minmax(") == 0 && lower.back() == ')') {
    const std::string inner = lower.substr(7, lower.size() - 8);
    const std::size_t comma = FindTopLevelComma(inner);
    if (comma == std::string::npos) {
      return track; // malformed minmax: auto
    }
    const std::string min_text = std::string(neko::base::Trim(inner.substr(0, comma)));
    const std::string max_text = std::string(neko::base::Trim(inner.substr(comma + 1)));
    track.min_is_min_content = min_text == "min-content";
    track.min_is_max_content = min_text == "max-content";
    track.max_is_max_content = max_text == "max-content";
    if (const std::optional<SizeSpec> spec = ParseSize(min_text, ctx)) {
      track.min_size = spec;
    }
    if (const std::optional<SizeSpec> spec = ParseSize(max_text, ctx)) {
      track.max_size = spec;
    }
    // An fr maximum makes the track flexible with the minimum enforced after
    // distribution (the common minmax(0, 1fr) idiom).
    if (max_text.size() > 2 && max_text.compare(max_text.size() - 2, 2, "fr") == 0) {
      const css::CssValue v = css::ParseCssValue(max_text.substr(0, max_text.size() - 2));
      if (v.type == css::CssValue::Type::kNumber && v.number > 0) {
        track.kind = GridTrack::Kind::kFr;
        track.fr = v.number;
      }
      return track;
    }
    if (track.min_is_min_content) {
      track.kind = GridTrack::Kind::kMinContent;
    } else if (track.min_is_max_content) {
      track.kind = GridTrack::Kind::kMaxContent;
    } else if (track.min_size.has_value() && track.max_size.has_value() &&
               !track.min_size.value().percent && !track.max_size.value().percent &&
               track.min_size.value().value == track.max_size.value().value) {
      // minmax(A, A): a fixed track of A.
      track.kind = GridTrack::Kind::kFixed;
      track.length = track.min_size.value().value;
    } else {
      // Distinct/partial bounds: an auto-sized track clamped into [min, max].
      track.kind = GridTrack::Kind::kAuto;
    }
    return track;
  }
  // Nfr
  if (lower.size() > 2 && lower.compare(lower.size() - 2, 2, "fr") == 0) {
    const css::CssValue v = css::ParseCssValue(lower.substr(0, lower.size() - 2));
    if (v.type == css::CssValue::Type::kNumber && v.number > 0) {
      track.kind = GridTrack::Kind::kFr;
      track.fr = v.number;
    }
    return track;
  }
  // Length / percentage.
  if (const std::optional<SizeSpec> spec = ParseSize(token, ctx)) {
    track.kind = GridTrack::Kind::kFixed;
    if (spec.value().percent) {
      track.percent = spec.value().value;
    } else {
      track.length = spec.value().value;
    }
  }
  return track;
}

// Parses a grid track list with named lines ("[a] 1fr [b] [c] 2fr") and
// repeat() (including line names inside the repeated segment).
ParsedGridTrackList ParseGridTrackList(const std::string& value, const SizeContext& ctx)
{
  ParsedGridTrackList out;
  out.lines.push_back({});
  for (const std::string& token : SplitGridList(value)) {
    const std::string lower = neko::base::ToLower(token);
    if (lower.size() >= 2 && lower.front() == '[' && lower.back() == ']') {
      AppendLineNames(token, out.lines.back());
      continue;
    }
    if (lower.compare(0, 7, "repeat(") == 0 && lower.back() == ')') {
      const std::string inner = token.substr(7, token.size() - 8);
      const std::size_t comma = FindTopLevelComma(inner);
      int count = 0;
      if (comma != std::string::npos) {
        const css::CssValue cv =
            css::ParseCssValue(std::string(neko::base::Trim(inner.substr(0, comma))));
        if (cv.type == css::CssValue::Type::kNumber) {
          // The repetition count is author-controlled and previously went
          // straight into a loop that materialised that many GridTrack
          // structs, with static_cast<int> applied to an unbounded double (UB
          // for counts above INT_MAX).  A stylesheet is untrusted remote
          // input, so the count needs a budget: `repeat(99999999, 1fr)` used to
          // hang the renderer for minutes.  Clamping keeps the declaration
          // usable (the tracks simply stop there) instead of failing the whole
          // rule; the ceiling matches the grid-line cap used for spans below.
          count = ClampGridCount(cv.number);
        }
        // auto-fill / auto-fit repeat counts are not supported: treated as
        // no tracks (documented approximation).
      }
      if (count > 0 && comma != std::string::npos) {
        const ParsedGridTrackList repeated = ParseGridTrackList(inner.substr(comma + 1), ctx);
        if (repeated.tracks.empty()) {
          for (int r = 0; r < count; ++r) {
            for (const std::string& name : repeated.lines[0]) {
              out.lines.back().push_back(name);
            }
          }
        } else {
          for (int r = 0; r < count; ++r) {
            for (const std::string& name : repeated.lines[0]) {
              out.lines.back().push_back(name);
            }
            for (std::size_t t = 0; t < repeated.tracks.size(); ++t) {
              out.tracks.push_back(repeated.tracks[t]);
              out.lines.push_back(repeated.lines[t + 1]);
            }
          }
        }
      }
      continue;
    }
    out.tracks.push_back(ParseGridTrackSize(token, ctx));
    out.lines.push_back({});
  }
  return out;
}

// Parses one grid line value: "auto", "<integer>", "<custom-ident>",
// "span <integer>", "span <custom-ident>".
void ParseGridLine(const std::string& text, GridPlacement& out)
{
  const std::string lower = neko::base::ToLower(text);
  if (lower == "auto" || lower.empty()) {
    out = GridPlacement{};
    return;
  }
  if (lower.compare(0, 5, "span ") == 0) {
    const std::string rest = std::string(neko::base::Trim(lower.substr(5)));
    const css::CssValue v = css::ParseCssValue(rest);
    if (v.type == css::CssValue::Type::kNumber && v.number >= 1) {
      out.kind = GridPlacement::Kind::kSpan;
      // Clamped: the span drives the layout occupancy grid
      // (row_span * col_span cells), so an unbounded author value turns a
      // few bytes of CSS into a multi-gigabyte allocation.
      out.span = ClampGridCount(v.number);
      out.name.clear();
      return;
    }
    if (const std::optional<std::string> ident = ParseGridIdent(rest)) {
      out.kind = GridPlacement::Kind::kSpan;
      out.span = 1;
      out.name = ident.value();
    }
    return;
  }
  const css::CssValue v = css::ParseCssValue(lower);
  if (v.type == css::CssValue::Type::kNumber && v.number != 0) {
    out.kind = GridPlacement::Kind::kLine;
    out.line = ClampGridLine(v.number);
    out.name.clear();
    return;
  }
  if (const std::optional<std::string> ident = ParseGridIdent(lower)) {
    out.kind = GridPlacement::Kind::kLine;
    out.line = 0;
    out.name = ident.value();
  }
}

// Parses the grid-column / grid-row shorthand:
//   auto | <line> | span <n> | <line> / <line> | <line> / span <n> | span <n> / <line>
// where a line may be a number or a custom-ident.
void ParseGridPlacementShorthand(const std::string& value, GridPlacement& start, GridPlacement& end)
{
  const std::vector<std::string> parts = SplitWhitespace(value);
  if (parts.empty()) {
    return;
  }
  // "span N" is a two-token unit.
  std::vector<std::string> units;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (parts[i] == "/") {
      continue; // separators are implicit
    }
    if (parts[i] == "span" && i + 1 < parts.size()) {
      units.push_back("span " + parts[i + 1]);
      ++i;
    } else {
      units.push_back(parts[i]);
    }
  }
  if (units.empty()) {
    return;
  }
  if (units.size() == 1) {
    // A single "span N" means "auto / span N" (the span belongs on the end
    // line); anything else sets the start line.
    if (units[0].compare(0, 5, "span ") == 0) {
      ParseGridLine(units[0], end);
    } else {
      ParseGridLine(units[0], start);
    }
    return;
  }
  ParseGridLine(units[0], start);
  ParseGridLine(units[1], end);
}

// Splits on '/' and trims each part.
std::vector<std::string> SplitOnSlash(const std::string& value)
{
  std::vector<std::string> parts;
  std::string current;
  for (const char c : value) {
    if (c == '/') {
      parts.push_back(std::string(neko::base::Trim(current)));
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  parts.push_back(std::string(neko::base::Trim(current)));
  return parts;
}

// Parses the grid-area shorthand:
//   <custom-ident> | <line> [ / <line> ]{0,3}
// The four components map to grid-row-start / grid-column-start /
// grid-row-end / grid-column-end.  A single custom-ident names a
// grid-template-areas area and expands to its <name>-start/<name>-end lines.
void ParseGridArea(const std::string& value,
                   GridPlacement& row_start,
                   GridPlacement& column_start,
                   GridPlacement& row_end,
                   GridPlacement& column_end)
{
  const std::vector<std::string> parts = SplitOnSlash(value);
  if (parts.empty()) {
    return;
  }
  if (parts.size() == 1) {
    if (const std::optional<std::string> ident = ParseGridIdent(parts[0])) {
      const std::string name = ident.value();
      row_start = GridPlacement{GridPlacement::Kind::kLine, 0, 1, name + "-start"};
      column_start = GridPlacement{GridPlacement::Kind::kLine, 0, 1, name + "-start"};
      row_end = GridPlacement{GridPlacement::Kind::kLine, 0, 1, name + "-end"};
      column_end = GridPlacement{GridPlacement::Kind::kLine, 0, 1, name + "-end"};
      return;
    }
    ParseGridLine(parts[0], row_start);
    return;
  }
  ParseGridLine(parts[0], row_start);
  ParseGridLine(parts[1], column_start);
  if (parts.size() > 2) {
    ParseGridLine(parts[2], row_end);
  }
  if (parts.size() > 3) {
    ParseGridLine(parts[3], column_end);
  }
}

// Parses grid-template-areas: quoted strings, one per row, of whitespace
// separated area names ("." = empty cell).  Returns an empty vector for
// invalid (non-rectangular or unterminated) input.
std::vector<std::vector<std::string>> ParseGridTemplateAreas(const std::string& value)
{
  std::vector<std::string> rows;
  std::size_t i = 0;
  while (i < value.size()) {
    if (value[i] == '"' || value[i] == '\'') {
      const char quote = value[i];
      ++i;
      std::string segment;
      while (i < value.size() && value[i] != quote) {
        segment.push_back(value[i]);
        ++i;
      }
      if (i >= value.size()) {
        return {}; // unterminated string
      }
      ++i; // closing quote
      rows.push_back(segment);
    } else {
      ++i;
    }
  }
  if (rows.empty()) {
    return {};
  }
  std::vector<std::vector<std::string>> area_rows;
  std::size_t cols = 0;
  for (const std::string& row : rows) {
    const std::vector<std::string> row_cells = SplitWhitespace(row);
    if (row_cells.empty()) {
      return {};
    }
    if (cols == 0) {
      cols = row_cells.size();
    } else if (row_cells.size() != cols) {
      return {}; // non-rectangular
    }
    area_rows.push_back(row_cells);
  }
  return area_rows;
}

// Parses grid-auto-flow: row | column, optionally with dense (dense alone
// means "row dense").
GridAutoFlow ParseGridAutoFlow(const std::string& value)
{
  const std::string lower = neko::base::ToLower(value);
  const bool dense = lower.find("dense") != std::string::npos;
  if (lower.find("column") != std::string::npos) {
    return dense ? GridAutoFlow::kColumnDense : GridAutoFlow::kColumn;
  }
  return dense ? GridAutoFlow::kRowDense : GridAutoFlow::kRow;
}

bool MediaQueryMatches(std::string_view prelude, float viewport_width, float viewport_height)
{
  auto trim = [](std::string_view value) { return neko::base::Trim(value); };
  auto parse_px = [](std::string_view value) -> std::optional<float> {
    const auto parsed = css::ParseCssValue(value);
    if (parsed.type == css::CssValue::Type::kNumber) {
      return parsed.number;
    }
    if (parsed.type == css::CssValue::Type::kLength && parsed.unit == "px") {
      return parsed.value;
    }
    return std::nullopt;
  };
  auto matches_branch = [&](std::string_view branch) {
    const std::string lower = neko::base::ToLower(branch);
    if (lower.find("print") != std::string::npos || lower.find("speech") != std::string::npos) {
      return false;
    }
    std::size_t start = 0;
    while (start < lower.size()) {
      const std::size_t open = lower.find('(', start);
      if (open == std::string::npos) {
        break;
      }
      const std::size_t close = lower.find(')', open + 1);
      if (close == std::string::npos) {
        return false;
      }
      const std::string condition = std::string(trim(lower.substr(open + 1, close - open - 1)));
      const std::size_t colon = condition.find(':');
      if (colon == std::string::npos) {
        return false;
      }
      const std::string feature = std::string(trim(condition.substr(0, colon)));
      const std::string value = std::string(trim(condition.substr(colon + 1)));
      if (feature == "min-width" || feature == "max-width" || feature == "width" ||
          feature == "min-height" || feature == "max-height" || feature == "height") {
        const auto threshold = parse_px(value);
        if (!threshold.has_value()) {
          return false;
        }
        const float actual =
            feature.find("height") != std::string::npos ? viewport_height : viewport_width;
        if ((feature.rfind("min-", 0) == 0 && actual < *threshold) ||
            (feature.rfind("max-", 0) == 0 && actual > *threshold) ||
            (feature == "width" && actual != *threshold) ||
            (feature == "height" && actual != *threshold)) {
          return false;
        }
      } else if (feature == "orientation") {
        const bool portrait = viewport_height >= viewport_width;
        if ((value == "portrait") != portrait) {
          return false;
        }
      } else {
        return false;
      }
      start = close + 1;
    }
    return true;
  };

  std::size_t start = 0;
  while (start <= prelude.size()) {
    const std::size_t comma = prelude.find(',', start);
    if (matches_branch(prelude.substr(
            start, comma == std::string_view::npos ? prelude.size() - start : comma - start))) {
      return true;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    start = comma + 1;
  }
  return false;
}

} // namespace

// Defined below, with the cascade-index helpers.
const css::StyleSheet& UaSheet();

namespace {

// The inherited style seeded at the document element (mirrors the CSS
// initial values ComputeElement falls back to).
ComputedStyle RootInheritedStyle()
{
  ComputedStyle root_style;
  root_style.display = Display::kBlock;
  root_style.font_size = 16;
  root_style.line_height = 19.2f;
  return root_style;
}

} // namespace

void StyleEngine::ApplyStyles(dom::Document& document)
{
  // Collect author sheets from <style> elements.  Externally loaded
  // <link rel=stylesheet> sheets (registered via SetExternalStylesheets) are
  // iterated directly by the cascade in ComputeElement — no per-Apply copy.
  author_sheets_.clear();
  std::vector<dom::Element*> style_elements = dom::QuerySelectorAll(document, "style");
  for (dom::Element* style : style_elements) {
    const std::string text = style->TextContent();
    // Reuse the parsed sheet when the element's text is unchanged (scripts
    // mutate the DOM every timer tick; re-parsing identical <style> content
    // on each pass is wasted work).
    auto it = author_parse_cache_.find(style);
    if (it != author_parse_cache_.end() && it->second.first == text) {
      author_sheets_.push_back(it->second.second); // copy; sheets are small
      continue;
    }
    css::StyleSheet sheet = css::ParseStyleSheet(text);
    author_sheets_.push_back(sheet);
    author_parse_cache_[style] = std::make_pair(text, std::move(sheet));
  }
  // Prune cache entries for <style> elements that no longer exist.
  if (author_parse_cache_.size() > style_elements.size()) {
    for (auto it = author_parse_cache_.begin(); it != author_parse_cache_.end();) {
      const bool alive = std::find(style_elements.begin(), style_elements.end(), it->first) !=
                         style_elements.end();
      it = alive ? std::next(it) : author_parse_cache_.erase(it);
    }
  }

  // Rebuild the rule index (cheap relative to the cascade) so per-element
  // matching only considers candidate rules.
  BuildCascadeIndex(document);

  styles_.clear();

  dom::Element* root = document.document_element();
  if (root == nullptr) {
    return;
  }

  // Collect every element currently in the document.  :hover / :active match
  // against the hovered/active element; those pointers can dangle if a script
  // removed the element from the DOM (the document pointer itself is stable
  // across such mutations, so Page cannot tell a hovered element went away).
  // Comparing pointer values in the set is safe even for a freed pointer; only
  // matching/dereferencing would be unsafe, which is what this guard prevents.
  std::unordered_set<const dom::Element*> alive;
  {
    std::vector<dom::Element*> stack{root};
    while (!stack.empty()) {
      dom::Element* element = stack.back();
      stack.pop_back();
      alive.insert(element);
      for (dom::Node* child : element->ChildNodes()) {
        if (child->node_type() == dom::NodeType::kElement) {
          stack.push_back(static_cast<dom::Element*>(child));
        }
      }
    }
  }
  if (hovered_ != nullptr && alive.find(hovered_) == alive.end()) {
    hovered_ = nullptr;
  }
  if (active_ != nullptr && alive.find(active_) == alive.end()) {
    active_ = nullptr;
  }

  ComputedStyle root_style = RootInheritedStyle();
  ComputeElement(*root, root_style, root_style.font_size);
}

namespace {

// Sibling-combinator bookkeeping for the scoped restyle.  A mutation on E
// can change a later sibling S's style only through a rule containing a
// sibling combinator (+ / ~).  When every such combinator is the chain's
// LAST link, the affected S must match the rule's subject (last) compound,
// so later siblings matching none of those compounds are skipped entirely.
// A rule that continues past its sibling combinator (.x + .y .z) can carry
// the subject deeper into any sibling's subtree: |unbounded| takes them all.
struct SiblingScope
{
  std::vector<css::ComplexSelector> subjects; // single-compound selectors
  bool unbounded = false;
};

void CollectSiblingRules(const std::vector<css::StyleRule>& rules, SiblingScope& out)
{
  for (const css::StyleRule& rule : rules) {
    for (const css::ComplexSelector& selector : rule.selectors) {
      bool sibling_chain = false;
      bool ends_with_sibling = true;
      for (std::size_t i = 0; i < selector.combinators.size(); ++i) {
        const css::Combinator combinator = selector.combinators[i];
        if (combinator == css::Combinator::kNextSibling ||
            combinator == css::Combinator::kSubsequentSibling) {
          sibling_chain = true;
          ends_with_sibling = (i + 1 == selector.combinators.size());
        }
      }
      if (!sibling_chain) {
        continue;
      }
      if (!ends_with_sibling) {
        out.unbounded = true;
        continue;
      }
      css::ComplexSelector subject;
      subject.compounds.push_back(selector.compounds.back());
      out.subjects.push_back(std::move(subject));
    }
  }
}

void CollectSiblingRules(const css::StyleSheet& sheet, SiblingScope& out)
{
  CollectSiblingRules(sheet.rules, out);
  for (const css::AtRule& at_rule : sheet.at_rules) {
    CollectSiblingRules(at_rule.rules, out);
  }
}

bool MatchesAnySubject(const dom::Element& element,
                       const SiblingScope& scope,
                       const css::MatchState& state)
{
  for (const css::ComplexSelector& subject : scope.subjects) {
    if (css::MatchesSelector(element, subject, &state)) {
      return true;
    }
  }
  return false;
}

} // namespace

bool StyleEngine::RestyleAffected(const std::vector<dom::Element*>& roots)
{
  if (roots.empty()) {
    return false;
  }
  if (styles_.empty()) {
    return true; // no full pass ran yet: conservative
  }

  // Closure: each root's subtree plus the subtrees of the later siblings a
  // sibling-combinator rule could reach (see SiblingScope).
  SiblingScope sibling_scope;
  CollectSiblingRules(UaSheet(), sibling_scope);
  for (const css::StyleSheet& sheet : author_sheets_) {
    CollectSiblingRules(sheet, sibling_scope);
  }
  for (const css::StyleSheet& sheet : external_sheets_) {
    CollectSiblingRules(sheet, sibling_scope);
  }
  const css::MatchState match_state{hovered_, active_};

  std::vector<dom::Element*> closure;
  {
    std::unordered_set<const dom::Element*> seen;
    for (dom::Element* root : roots) {
      if (seen.insert(root).second) {
        closure.push_back(root);
      }
      // Later siblings in one pass over the parent's children (repeatedly
      // scanning for "next" would be quadratic on wide parents).
      const dom::Node* parent = root->parent();
      if (parent == nullptr) {
        continue;
      }
      bool after_root = false;
      for (dom::Node* child : parent->ChildNodes()) {
        if (child == root) {
          after_root = true;
          continue;
        }
        if (!after_root || child->node_type() != dom::NodeType::kElement) {
          continue;
        }
        auto* sibling = static_cast<dom::Element*>(child);
        if (!sibling_scope.unbounded && !MatchesAnySubject(*sibling, sibling_scope, match_state)) {
          continue; // no sibling rule can style this one differently
        }
        if (seen.insert(sibling).second) {
          closure.push_back(sibling);
        }
      }
    }
  }

  // Top-down recompute: ComputeElement recurses into subtrees, so a closure
  // entry whose ancestor is already being recomputed is skipped (its style
  // lands from the ancestor's recursion).
  bool changed = false;
  std::unordered_set<const dom::Element*> covered;
  for (dom::Element* element : closure) {
    bool skip = false;
    for (const dom::Node* p = element->parent(); p != nullptr; p = p->parent()) {
      if (p->node_type() == dom::NodeType::kElement &&
          covered.count(static_cast<const dom::Element*>(p)) != 0) {
        skip = true;
        break;
      }
    }
    if (skip) {
      continue;
    }
    // The inherited value comes from the parent's cached style (the mutation
    // closure never touches ancestors, so it is current).
    ComputedStyle inherited = RootInheritedStyle();
    if (dom::Node* parent = element->parent();
        parent != nullptr && parent->node_type() == dom::NodeType::kElement) {
      const auto it = styles_.find(static_cast<const dom::Element*>(parent));
      if (it == styles_.end()) {
        return true; // inconsistent cache: fall back to a full pass
      }
      inherited = it->second;
    }

    // Snapshot the subtree, recompute, compare field by field.
    std::vector<dom::Element*> subtree;
    {
      std::vector<dom::Node*> stack{element};
      while (!stack.empty()) {
        dom::Node* node = stack.back();
        stack.pop_back();
        if (node->node_type() == dom::NodeType::kElement) {
          subtree.push_back(static_cast<dom::Element*>(node));
        }
        for (dom::Node* child : node->ChildNodes()) {
          stack.push_back(child);
        }
      }
    }
    std::unordered_map<const dom::Element*, ComputedStyle> before;
    before.reserve(subtree.size());
    for (dom::Element* e : subtree) {
      const auto it = styles_.find(e);
      if (it != styles_.end()) {
        before.emplace(e, it->second);
      }
    }

    ComputeElement(*element, inherited, inherited.font_size);

    for (dom::Element* e : subtree) {
      covered.insert(e);
      const auto now = styles_.find(e);
      const auto was = before.find(e);
      if (was == before.end() || now == styles_.end() || !(now->second == was->second)) {
        changed = true;
      }
    }
    // No early return: every closure element must end up recomputed (the
    // cached styles stay consistent); |changed| is only the report.
  }
  return changed;
}

std::vector<css::FontFaceRule> StyleEngine::FontFaces() const
{
  std::vector<css::FontFaceRule> out;
  for (const auto& sheet : external_sheets_) {
    for (const auto& face : sheet.font_faces) {
      out.push_back(face);
    }
  }
  for (const auto& sheet : author_sheets_) {
    for (const auto& face : sheet.font_faces) {
      out.push_back(face);
    }
  }
  return out;
}

void StyleEngine::SetExternalStylesheets(std::vector<css::StyleSheet> sheets)
{
  external_sheets_ = std::move(sheets);
}

void StyleEngine::SetAuthorSheetText(std::size_t index, const std::string& text)
{
  if (index >= author_sheets_.size()) {
    return;
  }
  // Re-parse and replace the Nth author sheet.  The caller keeps the DOM
  // <style> element's text in sync and re-runs the cascade (ReapplyStyles),
  // so this change persists across later ApplyStyles passes.
  author_sheets_[index] = css::ParseStyleSheet(text);
}

// The parsed HTML user-agent stylesheet, parsed once.  Returns a reference to
// a function-local static (NOT a copy — a `[] { static ...; return sheet; }()`
// lambda deduces a by-value return and leaves the caller with a dangling
// reference to a destroyed temporary, which is a use-after-free).
const css::StyleSheet& UaSheet()
{
  static const css::StyleSheet sheet = css::ParseStyleSheet(kUaStylesheet);
  return sheet;
}

namespace {

// True when |rule| is a rule of the UA stylesheet.  Used to tell a UA
// declaration apart from an author one (the cascade index mixes both, see
// Candidate::author).  The UA sheet is a function-local static whose rules live
// for the whole process, so rule addresses are stable and the lookup set can be
// built once.
bool IsUaRule(const css::StyleRule* rule)
{
  static const std::unordered_set<const css::StyleRule*> kUaRules = [] {
    std::unordered_set<const css::StyleRule*> rules;
    const auto add = [&rules](const std::vector<css::StyleRule>& list) {
      for (const css::StyleRule& entry : list) {
        rules.insert(&entry);
      }
    };
    add(UaSheet().rules);
    for (const css::AtRule& at_rule : UaSheet().at_rules) {
      add(at_rule.rules);
    }
    return rules;
  }();
  return kUaRules.count(rule) != 0;
}

// HTML common microsyntaxes, nonzero dimension values. Only a digit
// sequence with an optional fraction is consumed. A '%' must immediately
// follow it; exponents, signs and CSS units are not part of this grammar.
std::optional<SizeSpec> NonzeroHtmlDimension(std::string_view input)
{
  const std::size_t start = input.find_first_not_of(" \t\n\r\f");
  const auto digit = [](char c) { return c >= '0' && c <= '9'; };
  if (start == std::string_view::npos || !digit(input[start])) {
    return std::nullopt;
  }
  std::size_t i = start;
  double value = 0;
  while (i < input.size() && digit(input[i])) {
    value = value * 10 + (input[i++] - '0');
    // Bound untrusted lengths as for the renderer's HTML image dimensions.
    if (value > 1'000'000) {
      return std::nullopt;
    }
  }
  if (i < input.size() && input[i] == '.') {
    ++i;
    double scale = 0.1;
    while (i < input.size() && digit(input[i])) {
      value += (input[i++] - '0') * scale;
      scale *= 0.1;
    }
  }
  SizeSpec size;
  size.value = static_cast<float>(value);
  if (size.value == 0 || size.value > 1'000'000) {
    return std::nullopt;
  }
  size.percent = i < input.size() && input[i] == '%';
  return size;
}

// HTML rendering, grouping content and tables. Unrecognized values leave
// inheritance alone. Tables themselves use margins, not inherited alignment.
std::optional<TextAlign> HtmlAlignment(const dom::Element& element)
{
  const auto tag = element.tag_name();
  if (tag == "center") {
    return TextAlign::kCenter;
  }
  if (tag != "div" && tag != "td" && tag != "th" && tag != "tr" && tag != "thead" &&
      tag != "tbody" && tag != "tfoot") {
    return std::nullopt;
  }
  const auto attr = element.GetAttribute("align");
  if (!attr) {
    return std::nullopt;
  }
  const std::string value = base::ToLower(std::string(*attr));
  if (value == "center" || value == "middle") {
    return TextAlign::kCenter;
  }
  if (value == "right") {
    return TextAlign::kRight;
  }
  if (value == "left" || value == "justify") {
    return value == "left" ? TextAlign::kLeft : TextAlign::kJustify;
  }
  return std::nullopt;
}

} // namespace

void StyleEngine::BuildCascadeIndex(dom::Document& /*document*/)
{
  auto buckets = std::make_unique<CascadeBuckets>();

  const css::StyleSheet& ua = UaSheet();

  auto add_rule = [&buckets](const css::StyleRule& rule, const css::StyleSheet& sheet) {
    const int rule_index = static_cast<int>(buckets->rules.size());
    IndexedCascadeRule indexed;
    indexed.rule = &rule;
    indexed.sheet = &sheet;
    indexed.order = rule_index;
    for (const css::ComplexSelector& selector : rule.selectors) {
      indexed.specificities.push_back(SelectorSpecificity(selector));
      if (selector.compounds.empty()) {
        continue;
      }
      // Bucket by the rightmost compound's key.  A compound that carries both
      // an id and classes is keyed by the id only (most selective; an element
      // without the id cannot match).  Class compounds are keyed by every
      // class so an element carrying any of them finds the rule; full
      // matching still runs on the candidates.  Tag/pseudo/attribute-only
      // compounds use the tag bucket or the universal bucket.
      const css::CompoundSelector& rightmost = selector.compounds.back();
      if (rightmost.id.has_value()) {
        buckets->by_id[*rightmost.id].push_back(rule_index);
      } else if (!rightmost.classes.empty()) {
        for (const std::string& cls : rightmost.classes) {
          buckets->by_class[cls].push_back(rule_index);
        }
      } else if (rightmost.tag.has_value()) {
        buckets->by_tag[*rightmost.tag].push_back(rule_index);
      } else {
        buckets->universal.push_back(rule_index);
      }
    }
    buckets->rules.push_back(std::move(indexed));
  };

  auto add_sheet = [&add_rule, this](const css::StyleSheet& sheet) {
    for (const css::StyleRule& rule : sheet.rules) {
      add_rule(rule, sheet);
    }
    for (const css::AtRule& at_rule : sheet.at_rules) {
      if (at_rule.name == "media" &&
          !MediaQueryMatches(at_rule.prelude, viewport_width_, viewport_height_)) {
        continue;
      }
      for (const css::StyleRule& rule : at_rule.rules) {
        add_rule(rule, sheet);
      }
    }
  };

  add_sheet(ua);
  for (const css::StyleSheet& sheet : author_sheets_) {
    add_sheet(sheet);
  }
  for (const css::StyleSheet& sheet : external_sheets_) {
    add_sheet(sheet);
  }

  buckets_ = std::move(buckets);
}

bool StyleEngine::SetViewport(float width, float height)
{
  const float w = width > 0 ? width : 800;
  const float h = height > 0 ? height : 600;
  if (w == viewport_width_ && h == viewport_height_) {
    return false;
  }
  viewport_width_ = w;
  viewport_height_ = h;
  return true;
}

const ComputedStyle& StyleEngine::StyleFor(const dom::Element& element) const
{
  const auto it = styles_.find(&element);
  if (it != styles_.end()) {
    return it->second;
  }
  static const ComputedStyle kDefault;
  return kDefault;
}

void StyleEngine::ComputeElement(dom::Element& element,
                                 const ComputedStyle& inherited,
                                 float root_font_size)
{
  // Collect all matching declarations for this element.
  struct Candidate
  {
    const css::Declaration* declaration;
    css::Specificity specificity;
    int order;
    // Whether the declaration comes from an author sheet or the style
    // attribute rather than the UA sheet.  Needed both by the cascade
    // precedence below and by the presentational hint further down: a hint
    // loses to *any* author-origin declaration (CSS Cascade 5 section 6.1
    // puts the hint origin below the author origin).
    bool author;
    const css::StyleSheet* sheet = nullptr; // inline declarations have no sheet
  };
  // CSS Cascade 5 §6.1 precedence, lowest rank first: UA normal < user normal
  // < author normal < animations < author !important < user !important < UA
  // !important < transitions.  This engine has no user origin, animations or
  // transitions, so the pairs collapse to four ranks.  Origin is compared
  // *before* specificity: `input[type=submit]` in the UA sheet is (0,1,1) and
  // still loses to an author `input { ... }` at (0,0,1).
  const auto cascade_rank = [](const css::Declaration* declaration, bool author) {
    return (author ? 1 : 0) + (declaration->important ? 2 : 0);
  };
  std::vector<Candidate> candidates;
  int order = 0;
  const css::MatchState match_state{hovered_, active_};

  if (buckets_ != nullptr) {
    // Gather candidate rules from the buckets keyed by this element's id,
    // classes and tag, plus the universal bucket.  A rule can be reachable
    // through several buckets (id + class, or multiple classes); dedupe by
    // sorting the indices, which also restores document order for the
    // cascade tie-break.
    const CascadeBuckets& buckets = *buckets_;
    std::vector<int> candidate_indices;
    candidate_indices.reserve(16);
    candidate_indices.insert(
        candidate_indices.end(), buckets.universal.begin(), buckets.universal.end());
    if (const std::optional<std::string_view> id = element.Id()) {
      const std::string id_key(*id);
      const auto it = buckets.by_id.find(id_key);
      if (it != buckets.by_id.end()) {
        candidate_indices.insert(candidate_indices.end(), it->second.begin(), it->second.end());
      }
    }
    for (const std::string_view cls : element.ClassList()) {
      const std::string cls_key(cls);
      const auto it = buckets.by_class.find(cls_key);
      if (it != buckets.by_class.end()) {
        candidate_indices.insert(candidate_indices.end(), it->second.begin(), it->second.end());
      }
    }
    {
      const std::string tag_key(element.tag_name());
      const auto it = buckets.by_tag.find(tag_key);
      if (it != buckets.by_tag.end()) {
        candidate_indices.insert(candidate_indices.end(), it->second.begin(), it->second.end());
      }
    }
    std::sort(candidate_indices.begin(), candidate_indices.end());
    candidate_indices.erase(std::unique(candidate_indices.begin(), candidate_indices.end()),
                            candidate_indices.end());

    for (const int rule_index : candidate_indices) {
      const IndexedCascadeRule& indexed = buckets.rules[static_cast<std::size_t>(rule_index)];
      for (std::size_t si = 0; si < indexed.rule->selectors.size(); ++si) {
        if (!css::MatchesSelector(element, indexed.rule->selectors[si], &match_state)) {
          continue;
        }
        const css::Specificity& specificity = indexed.specificities[si];
        const bool author = !IsUaRule(indexed.rule);
        for (const css::Declaration& declaration : indexed.rule->declarations) {
          candidates.push_back(
              Candidate{&declaration, specificity, order++, author, indexed.sheet});
        }
      }
    }
  }

  // Inline style attribute (highest authority among normal declarations).
  std::vector<css::Declaration> inline_decls;
  const std::optional<std::string_view> inline_style = element.GetAttribute("style");
  if (inline_style.has_value()) {
    inline_decls = css::ParseDeclarationBlock(inline_style.value());
  }

  // Parse inline declarations first so their addresses stay stable while the
  // candidate list is built (no reallocation of the container holding them).
  for (const css::Declaration& declaration : inline_decls) {
    candidates.push_back(Candidate{&declaration, kInlineSpecificity, order++, /*author=*/true});
  }

  // Cascade: origin/importance rank > specificity > order.  Declarations are
  // normalized
  // to their physical properties first (logical properties expanded, see
  // NormalizeDeclaration), and the winning value per property is stored so
  // var() references can be resolved after the custom properties are known.
  struct Winner : Candidate
  {
    std::string value; // physical (normalized) value text
  };
  std::map<std::string, Winner> winners;
  // Whether any author-origin declaration for `display` matched this element.
  // The presentational hint below is below the author origin, so such a
  // declaration suppresses it even when the UA sheet wins the flattened pool
  // (this engine sorts by importance/specificity/order, not by origin).
  bool author_declares_display = false;
  for (const Candidate& candidate : candidates) {
    for (auto& normalized : NormalizeDeclaration(*candidate.declaration)) {
      const std::string& property = normalized.first;
      const std::string& value = normalized.second;
      if (candidate.author && property == "display") {
        author_declares_display = true;
      }
      auto existing = winners.find(property);
      if (existing == winners.end()) {
        winners.emplace(property, Winner{candidate, value});
        continue;
      }
      const Winner& current = existing->second;
      bool replace = false;
      const int rank = cascade_rank(candidate.declaration, candidate.author);
      const int current_rank = cascade_rank(current.declaration, current.author);
      if (rank != current_rank) {
        replace = rank > current_rank;
      } else if (candidate.specificity.a != current.specificity.a ||
                 candidate.specificity.b != current.specificity.b ||
                 candidate.specificity.c != current.specificity.c) {
        replace = current.specificity < candidate.specificity;
      } else {
        replace = candidate.order > current.order;
      }
      if (replace) {
        existing->second = Winner{candidate, value};
      }
    }
  }

  // CSS-wide keywords (CSS Cascade 5 section 6): `inherit`, `initial`,
  // `unset` and `revert` apply to *every* property, but each per-property
  // handler below only recognises its own keywords.  An unrecognised value
  // therefore used to fall through to whatever `out` already held, which for
  // most properties is the *initial* value -- so `display: inherit` replaced
  // the UA sheet's `block` with the initial `inline` and destroyed the block
  // layout of every element the author wrote that way, and `color: inherit`
  // resolved to black instead of the parent's colour.
  //
  // The inherited subset below is initialised from |inherited|, so for those
  // properties `inherit`/`unset` are honoured simply by not letting the
  // declaration through, and `initial`/`revert` by restoring the initial
  // value.  `display` needs explicit handling: it *is* an inherited property,
  // but the UA stylesheet sits above inheritance in the cascade, so a plain
  // "copy the parent's value" would be wrong for every element the UA sheet
  // does not style.
  const ComputedStyle initial_style{};
  const auto css_wide = [](const std::string& value) {
    if (value == "inherit") {
      return 1; // inherit
    }
    if (value == "unset") {
      return 2; // unset: inherit for inherited properties, initial otherwise
    }
    if (value == "initial") {
      return 3;
    }
    if (value == "revert") {
      return 4;
    }
    return 0;
  };
  // Properties whose computed value `out` starts from |inherited| (the block
  // just below).  Kept in sync with it explicitly.
  const auto resolve_inherited_subset = [&inherited](ComputedStyle& out,
                                                     const std::string& property,
                                                     int action) {
    if (property == "color") {
      out.color = (action == 3 || action == 4) ? std::optional<css::Color>{} : inherited.color;
    } else if (property == "fill") {
      out.fill = (action == 3 || action == 4) ? std::optional<css::Color>{} : inherited.fill;
      out.fill_none = (action == 3 || action == 4) ? false : inherited.fill_none;
      out.fill_current = (action == 3 || action == 4) ? false : inherited.fill_current;
    } else if (property == "stroke") {
      out.stroke = (action == 3 || action == 4) ? std::optional<css::Color>{} : inherited.stroke;
      out.stroke_none = (action == 3 || action == 4) ? false : inherited.stroke_none;
      out.stroke_current = (action == 3 || action == 4) ? false : inherited.stroke_current;
    } else if (property == "font-size") {
      out.font_size = (action == 3 || action == 4) ? 16.0f : inherited.font_size;
    } else if (property == "font-weight") {
      out.font_weight = (action == 3 || action == 4) ? 400 : inherited.font_weight;
    } else if (property == "font-style") {
      out.font_italic = (action == 3 || action == 4) ? false : inherited.font_italic;
    } else if (property == "font-family") {
      out.font_family =
          (action == 3 || action == 4) ? std::string("sans-serif") : inherited.font_family;
    } else if (property == "line-height") {
      out.line_height = (action == 3 || action == 4) ? 19.2f : inherited.line_height;
    } else if (property == "text-align") {
      out.text_align = (action == 3 || action == 4) ? TextAlign::kLeft : inherited.text_align;
      out.align_descendants = action <= 2 && inherited.align_descendants;
    } else if (property == "text-decoration") {
      // text-decoration is modelled as an inherited property so the
      // decoration propagates to descendant text runs; see the resolver.
      out.text_decoration_underline =
          (action == 3 || action == 4) ? false : inherited.text_decoration_underline;
      out.text_decoration_line_through =
          (action == 3 || action == 4) ? false : inherited.text_decoration_line_through;
      out.text_decoration_style = (action == 3 || action == 4)
                                      ? TextDecorationStyle::kSolid
                                      : inherited.text_decoration_style;
    } else if (property == "list-style-type") {
      out.list_style_type =
          (action == 3 || action == 4) ? ListStyleType::kDisc : inherited.list_style_type;
    } else if (property == "white-space") {
      out.white_space = (action == 3 || action == 4) ? WhiteSpace::kNormal : inherited.white_space;
    } else if (property == "pointer-events") {
      out.pointer_events =
          (action == 3 || action == 4) ? PointerEvents::kAuto : inherited.pointer_events;
    } else if (property == "visibility") {
      out.visibility = (action == 3 || action == 4) ? Visibility::kVisible : inherited.visibility;
    } else {
      return false;
    }
    return true;
  };

  // Resolve the computed style.
  ComputedStyle out;
  out.color = inherited.color;
  out.fill = inherited.fill;
  out.fill_none = inherited.fill_none;
  out.fill_current = inherited.fill_current;
  out.stroke = inherited.stroke;
  out.stroke_none = inherited.stroke_none;
  out.stroke_current = inherited.stroke_current;
  out.font_size = inherited.font_size;
  out.font_weight = inherited.font_weight;
  out.font_italic = inherited.font_italic;
  out.font_family = inherited.font_family;
  out.line_height = inherited.line_height;
  out.text_align = inherited.text_align;
  out.text_decoration_underline = inherited.text_decoration_underline;
  out.text_decoration_line_through = inherited.text_decoration_line_through;
  out.text_decoration_style = inherited.text_decoration_style;
  out.list_style_type = inherited.list_style_type;
  out.white_space = inherited.white_space;
  out.visibility = inherited.visibility;
  out.pointer_events = inherited.pointer_events;
  out.custom_properties = inherited.custom_properties;

  // Resolve presentational hints before removing CSS-wide keywords: even
  // an explicit 'initial' must be able to suppress an HTML hint.
  if (!winners.contains("text-align")) {
    const auto hint = HtmlAlignment(element);
    out.text_align = hint.value_or(inherited.text_align);
    out.align_descendants = hint.has_value() || inherited.align_descendants;
  }
  if (element.tag_name() == "table" && !winners.contains("margin") &&
      base::AsciiEqualsIgnoreCase(std::string(element.GetAttribute("align").value_or("")),
                                  "center")) {
    out.margin_left_auto = !winners.contains("margin-left");
    out.margin_right_auto = !winners.contains("margin-right");
  }
  if ((element.tag_name() == "table" || element.tag_name() == "td" || element.tag_name() == "th") &&
      !winners.contains("width")) {
    if (const auto width = element.GetAttribute("width")) {
      out.width = NonzeroHtmlDimension(*width);
    }
  }

  // Apply the CSS-wide keywords resolved above and drop them from |winners|
  // so the per-property handlers below never see them.
  for (auto it = winners.begin(); it != winners.end();) {
    const int action = css_wide(it->second.value);
    if (action == 0) {
      ++it;
      continue;
    }
    if (resolve_inherited_subset(out, it->first, action)) {
      it = winners.erase(it);
      continue;
    }
    if (it->first == "box-sizing") {
      // Resets commonly put border-box on html and explicitly inherit it
      // on descendants. Without that keyword the property is non-inherited.
      out.box_sizing = action == 1 ? inherited.box_sizing : BoxSizing::kContentBox;
      it = winners.erase(it);
      continue;
    }
    if (it->first == "display") {
      // `display` is inherited (CSS Display 3 section 2.1), but the UA
      // stylesheet outranks inheritance, so only an explicit `inherit` /
      // `unset` copies the parent's value.  `initial` / `revert` mean the
      // initial value, which is `inline`.
      out.display = (action == 3 || action == 4) ? Display::kInline : inherited.display;
      it = winners.erase(it);
      continue;
    }
    // For every other property the value is left at the initial value, which
    // is already what `out` holds -- but the declaration must still be dropped
    // so the handler does not misparse the keyword as a real value.
    if (action == 3 || action == 4) {
      it = winners.erase(it);
      continue;
    }
    // `inherit` / `unset` on a non-inherited property: `unset` is already the
    // initial value.  `inherit` would need this property's value copied from
    // |inherited|, which is a per-property mapping; leaving it at the initial
    // value is the documented approximation (see the compatibility matrix).
    ++it;
  }

  // CSS custom properties (CSS Custom Properties for Cascading Variables
  // Level 1 §2): inherited by default, then overridden by this element's
  // winning declarations.  var() inside a custom property value resolves
  // against the inherited set (approximation: a reference to a property
  // defined on this same element resolves only if it sorts earlier in the
  // map; chained custom properties on one element are a documented
  // limitation).
  for (const auto& entry : winners) {
    if (entry.first.rfind("--", 0) != 0) {
      continue;
    }
    if (const std::optional<std::string> resolved =
            ResolveVars(entry.second.value, out.custom_properties)) {
      out.custom_properties.Set(entry.first, *resolved);
    }
  }

  // Per-element resolved declarations: physical property names with var()
  // substituted.  find() returns pointers into this map, so the resolution is
  // transparent to the property handlers below.  A declaration whose var()
  // could not be resolved is dropped (invalid at computed-value time).
  std::map<std::string, css::Declaration> resolved_decls;
  for (const auto& entry : winners) {
    if (entry.first.rfind("--", 0) == 0) {
      continue; // custom properties are not applied to ComputedStyle directly
    }
    const std::optional<std::string> resolved =
        ResolveVars(entry.second.value, out.custom_properties);
    if (!resolved.has_value()) {
      continue;
    }
    css::Declaration decl;
    decl.property = entry.first;
    decl.value = *resolved;
    decl.important = entry.second.declaration->important;
    resolved_decls.emplace(entry.first, std::move(decl));
  }

  auto find = [&](std::string_view property) -> const css::Declaration* {
    const auto it = resolved_decls.find(std::string(property));
    return it == resolved_decls.end() ? nullptr : &it->second;
  };

  const bool font_size_set = find("font-size") != nullptr;
  const bool line_height_set = find("line-height") != nullptr;

  // font-size first (em/rem depend on it).  Percentages are relative to the
  // inherited size; viewport units to the engine viewport; calc()/min()/max()/
  // clamp() resolve at style time (all arguments are absolute once units are
  // applied, so the containing value is only used for percentages).
  if (const css::Declaration* d = find("font-size")) {
    const SizeContext inherited_ctx{
        inherited.font_size, root_font_size, viewport_width_, viewport_height_};
    if (const std::optional<SizeSpec> math = ParseMathFunction(d->value, inherited_ctx)) {
      out.font_size = ResolveSpec(math.value(), inherited.font_size);
    } else {
      const css::CssValue v = css::ParseCssValue(d->value);
      if (v.type == css::CssValue::Type::kLength) {
        if (v.is_percent) {
          out.font_size = inherited.font_size * v.value / 100.0f;
        } else if (v.unit == "em") {
          out.font_size = inherited.font_size * v.value;
        } else if (v.unit == "rem") {
          out.font_size = root_font_size * v.value;
        } else if (v.unit == "vw") {
          out.font_size = v.value * inherited_ctx.viewport_width / 100.0f;
        } else if (v.unit == "vh") {
          out.font_size = v.value * inherited_ctx.viewport_height / 100.0f;
        } else {
          out.font_size = v.value;
        }
      } else if (v.type == css::CssValue::Type::kKeyword) {
        static const std::map<std::string, float> kSizes = {{"xx-small", 9.0f},
                                                            {"x-small", 10.0f},
                                                            {"small", 13.0f},
                                                            {"medium", 16.0f},
                                                            {"large", 18.0f},
                                                            {"x-large", 24.0f},
                                                            {"xx-large", 32.0f}};
        const auto it = kSizes.find(v.text);
        if (it != kSizes.end()) {
          out.font_size = it->second;
        } else if (v.text == "smaller") {
          out.font_size = inherited.font_size * 0.8f;
        } else if (v.text == "larger") {
          out.font_size = inherited.font_size * 1.2f;
        }
      }
    }
  }

  // Length context for the remaining properties: font size is final now, so
  // em/rem and viewport units resolve against it.
  const SizeContext size_ctx{out.font_size, root_font_size, viewport_width_, viewport_height_};

  // font-weight.
  if (const css::Declaration* d = find("font-weight")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      out.font_weight = static_cast<int>(v.number);
    } else if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "bold") {
        out.font_weight = 700;
      } else if (v.text == "normal") {
        out.font_weight = 400;
      }
    }
  }

  // font-family.  The value collector re-quotes string tokens; a single
  // fully-quoted family is stored without the quotes (the font registry
  // looks families up by bare name).
  if (const css::Declaration* d = find("font-family")) {
    std::string family = d->value;
    if (family.size() >= 2 && ((family.front() == '"' && family.back() == '"') ||
                               (family.front() == '\'' && family.back() == '\''))) {
      family = family.substr(1, family.size() - 2);
    }
    out.font_family = family;
  }

  // font-style.
  if (const css::Declaration* d = find("font-style")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      out.font_italic = (v.text == "italic" || v.text == "oblique");
    }
  }

  // object-fit.
  if (const css::Declaration* d = find("object-fit")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "contain") {
        out.object_fit = ObjectFit::kContain;
      } else if (v.text == "cover") {
        out.object_fit = ObjectFit::kCover;
      } else if (v.text == "none") {
        out.object_fit = ObjectFit::kNone;
      } else if (v.text == "scale-down") {
        out.object_fit = ObjectFit::kScaleDown;
      }
    }
  }

  // vertical-align.
  if (const css::Declaration* d = find("vertical-align")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "middle") {
        out.vertical_align = VerticalAlign::kMiddle;
      } else if (v.text == "top") {
        out.vertical_align = VerticalAlign::kTop;
      } else if (v.text == "bottom") {
        out.vertical_align = VerticalAlign::kBottom;
      } else if (v.text == "text-top") {
        out.vertical_align = VerticalAlign::kTextTop;
      } else if (v.text == "text-bottom") {
        out.vertical_align = VerticalAlign::kTextBottom;
      }
    }
  }

  // line-height.
  if (const css::Declaration* d = find("line-height")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      out.line_height = out.font_size * v.number;
    } else if (v.type == css::CssValue::Type::kLength) {
      out.line_height = v.is_percent ? out.font_size * v.value / 100.0f
                                     : (v.unit == "em" ? out.font_size * v.value : v.value);
    }
  }

  // `line-height: normal` scales with the font size. ComputedStyle stores
  // line-height as absolute px, so an element that changes font-size without
  // an explicit line-height must re-derive it from the inherited ratio
  // (default 19.2/16 = 1.2) instead of keeping the parent's stale value.
  if (font_size_set && !line_height_set) {
    out.line_height = out.font_size * (inherited.line_height / inherited.font_size);
  }

  // color / text-align.
  if (const css::Declaration* d = find("color")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kColor) {
      out.color = v.color;
    }
  }
  // background-clip: text (CSS Backgrounds 3 §7.4, plus the -webkit- legacy
  // form) paints the background clipped to the glyph outlines.  Clipped
  // painting is not implemented; the effect is normally paired with a fully
  // transparent fill (gradient headlines), which would render the text
  // invisible.  Drop a fully transparent fill in favor of the inherited color
  // instead.  Documented deviation: such text paints in the normal color
  // rather than the clipped gradient.
  const auto clips_background_to_text = [&](std::string_view property) {
    const css::Declaration* d = find(property);
    if (d == nullptr) {
      return false;
    }
    const css::CssValue v = css::ParseCssValue(d->value);
    return v.type == css::CssValue::Type::kKeyword && v.text == "text";
  };
  if ((clips_background_to_text("background-clip") ||
       clips_background_to_text("-webkit-background-clip")) &&
      out.color.has_value() && out.color->a == 0) {
    out.color = inherited.color;
  }
  if (const css::Declaration* d = find("text-align")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "center") {
        out.text_align = TextAlign::kCenter;
      } else if (v.text == "right") {
        out.text_align = TextAlign::kRight;
      } else if (v.text == "justify") {
        out.text_align = TextAlign::kJustify;
      } else {
        out.text_align = TextAlign::kLeft;
      }
    }
  }
  if (const css::Declaration* d = find("text-decoration")) {
    // text-decoration shorthand: <line> || <style> || <color> || <thickness>
    // (CSS Text Decoration 3 §2.3).  Only the line keywords none / underline /
    // line-through and the styles solid / dotted are modelled; overline,
    // blink, the other styles, colours and thickness are NOT IMPLEMENTED and
    // ignored (the declaration still applies its recognised components).
    const std::vector<std::string> parts = SplitWhitespace(d->value);
    bool recognised = false;
    bool none = false;
    bool underline = false;
    bool line_through = false;
    TextDecorationStyle line_style = TextDecorationStyle::kSolid;
    for (const std::string& part : parts) {
      if (part == "none") {
        none = true;
        recognised = true;
      } else if (part == "underline") {
        underline = true;
        recognised = true;
      } else if (part == "line-through") {
        line_through = true;
        recognised = true;
      } else if (part == "solid") {
        line_style = TextDecorationStyle::kSolid;
        recognised = true;
      } else if (part == "dotted") {
        line_style = TextDecorationStyle::kDotted;
        recognised = true;
      }
    }
    if (recognised) {
      out.text_decoration_underline = !none && underline;
      out.text_decoration_line_through = !none && line_through;
      out.text_decoration_style = none ? TextDecorationStyle::kSolid : line_style;
    }
  }

  // fill / stroke (CSS Fill and Stroke 3 §4–5 subset): the SVG paint
  // properties are inherited.  `none` disables the paint; `currentColor`
  // leaves a marker (each element resolves it against its own color when the
  // inline-SVG serializer re-embeds the used value).  Paint servers
  // (url(#...)) are NOT IMPLEMENTED and ignored, leaving the markup's own
  // attribute in charge.
  const auto apply_paint_property =
      [&](const char* name, std::optional<css::Color>& color, bool& none, bool& current) {
        const css::Declaration* d = find(name);
        if (d == nullptr) {
          return;
        }
        const css::CssValue v = css::ParseCssValue(d->value);
        if (v.type == css::CssValue::Type::kColor) {
          color = v.color;
          none = false;
          current = false;
        } else if (v.type == css::CssValue::Type::kKeyword) {
          if (v.text == "none") {
            none = true;
            color.reset();
            current = false;
          } else if (v.text == "currentcolor") {
            current = true;
            none = false;
            color.reset();
          }
        }
      };
  apply_paint_property("fill", out.fill, out.fill_none, out.fill_current);
  apply_paint_property("stroke", out.stroke, out.stroke_none, out.stroke_current);

  // visibility (CSS 2.2 §11.2).  Inherited (see resolve_inherited_subset), so
  // a hidden container hides its subtree unless a descendant declares
  // visibility:visible again.  `collapse` behaves as `hidden` for everything
  // except table rows/columns in the spec; the table variants are NOT
  // IMPLEMENTED and treated as hidden (browsers do the same on non-table
  // boxes).
  if (const css::Declaration* d = find("visibility")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "hidden" || v.text == "collapse") {
        out.visibility = Visibility::kHidden;
      } else if (v.text == "visible") {
        out.visibility = Visibility::kVisible;
      }
    }
  }

  // pointer-events (CSS UI 4 §6.6): only auto/none; the SVG paint-server
  // keywords (fill/stroke/...) fall back to the inherited value here.
  if (const css::Declaration* d = find("pointer-events")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "none") {
        out.pointer_events = PointerEvents::kNone;
      } else if (v.text == "auto") {
        out.pointer_events = PointerEvents::kAuto;
      }
    }
  }

  // display.
  if (const css::Declaration* d = find("display")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "block") {
        out.display = Display::kBlock;
      } else if (v.text == "grid") {
        out.display = Display::kGrid;
      } else if (v.text == "inline-grid") {
        out.display = Display::kInlineGrid;
      } else if (v.text == "flex") {
        out.display = Display::kFlex;
      } else if (v.text == "inline-flex") {
        out.display = Display::kInlineFlex;
      } else if (v.text == "inline") {
        out.display = Display::kInline;
      } else if (v.text == "inline-block") {
        out.display = Display::kInlineBlock;
      } else if (v.text == "-webkit-box") {
        // The legacy 2009 Flexible Box container (prefixed WebKit).  It is a
        // block-level flex container; the layout engine's flex implementation
        // handles the modern subset the legacy properties map onto (see the
        // -webkit-box-* property handlers below).  Blink kept this mapping for
        // compatibility; real pages (bilibili's video-card titles) depend on
        // it.  `-webkit-line-clamp` alone is NOT IMPLEMENTED (see the
        // compatibility matrix): clamping works when the box has a definite
        // height or max-height, which is the common pattern.
        out.display = Display::kFlex;
      } else if (v.text == "-webkit-inline-box") {
        out.display = Display::kInlineFlex;
      } else if (v.text == "none") {
        out.display = Display::kNone;
      } else if (v.text == "table") {
        out.display = Display::kTable;
      } else if (v.text == "table-row-group" || v.text == "table-header-group" ||
                 v.text == "table-footer-group") {
        out.display = Display::kTableRowGroup;
      } else if (v.text == "table-row") {
        out.display = Display::kTableRow;
      } else if (v.text == "table-cell") {
        out.display = Display::kTableCell;
      } else if (v.text == "table-caption") {
        out.display = Display::kTableCaption;
      } else if (v.text == "list-item") {
        out.display = Display::kListItem;
      }
    }
  }

  // §15.3.1 Hidden elements: the hidden attribute is a presentational hint that
  // sets display:none, on any element (not just the ones the UA sheet styles).
  // A presentational hint sits below the author origin in the cascade origin
  // order (CSS Cascade 5 §6.1) and above the UA sheet, so an author declaration
  // for `display` -- a stylesheet rule or the style attribute -- suppresses it,
  // while the UA sheet's own element-specific `display` does not.  The spec
  // also expects `hidden=until-found` (content-visibility:hidden) and the
  // `embed` exception; both are NOT IMPLEMENTED and are treated as display:none.
  if (element.HasAttribute("hidden") && !author_declares_display) {
    out.display = Display::kNone;
  }

  // list-style-type (CSS Lists 3 §4.1).  Inherited, so it applies to the
  // marker boxes of the element's <li> descendants.
  //
  if (const css::Declaration* d = find("list-style-type")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "none") {
        out.list_style_type = ListStyleType::kNone;
      } else if (v.text == "disc") {
        out.list_style_type = ListStyleType::kDisc;
      } else if (v.text == "circle") {
        out.list_style_type = ListStyleType::kCircle;
      } else if (v.text == "square") {
        out.list_style_type = ListStyleType::kSquare;
      } else if (v.text == "decimal") {
        out.list_style_type = ListStyleType::kDecimal;
      } else if (v.text == "lower-alpha" || v.text == "lower-latin") {
        out.list_style_type = ListStyleType::kLowerAlpha;
      } else if (v.text == "upper-alpha" || v.text == "upper-latin") {
        out.list_style_type = ListStyleType::kUpperAlpha;
      } else if (v.text == "lower-roman") {
        out.list_style_type = ListStyleType::kLowerRoman;
      } else if (v.text == "upper-roman") {
        out.list_style_type = ListStyleType::kUpperRoman;
      }
    }
  }

  // Legacy 2009 Flexible Box properties (prefixed WebKit): -webkit-box-orient,
  // -webkit-box-flex, -webkit-box-pack, -webkit-box-align and
  // -webkit-box-ordinal-group.  They map onto the modern flex model (the same
  // compatibility mapping Blink carried); the handlers run before their modern
  // counterparts so an explicit flex-direction / flex-grow / justify-content /
  // align-items / order declaration wins when both are present.
  if (const css::Declaration* d = find("-webkit-box-orient")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "vertical" || v.text == "block-axis") {
        out.flex_direction = FlexDirection::kColumn;
      } else if (v.text == "horizontal" || v.text == "inline-axis") {
        out.flex_direction = FlexDirection::kRow;
      }
    }
  }
  if (const css::Declaration* d = find("-webkit-box-flex")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      // Legacy flexible items absorb the free space proportionally to their
      // box-flex values; approximating that with flex-grow over the content
      // base size (flex-basis:auto) matches the legacy "preferred size plus
      // share of the extra space" arithmetic for the one-flexible-item case
      // that real pages use.
      out.flex_grow = std::max(0.0f, v.number);
    }
  }
  if (const css::Declaration* d = find("-webkit-box-pack")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "center") {
        out.justify_content = JustifyContent::kCenter;
      } else if (v.text == "end") {
        out.justify_content = JustifyContent::kFlexEnd;
      } else if (v.text == "justify") {
        out.justify_content = JustifyContent::kSpaceBetween;
      } else {
        out.justify_content = JustifyContent::kFlexStart;
      }
    }
  }
  if (const css::Declaration* d = find("-webkit-box-align")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "center") {
        out.align_items = AlignItems::kCenter;
      } else if (v.text == "end") {
        out.align_items = AlignItems::kFlexEnd;
      } else if (v.text == "start") {
        out.align_items = AlignItems::kFlexStart;
      } else if (v.text == "baseline") {
        out.align_items = AlignItems::kBaseline;
      } else {
        out.align_items = AlignItems::kStretch;
      }
    }
  }
  if (const css::Declaration* d = find("-webkit-box-ordinal-group")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      out.order = static_cast<int>(v.number);
    }
  }

  // flex-direction (flex container).
  if (const css::Declaration* d = find("flex-direction")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "row-reverse") {
        out.flex_direction = FlexDirection::kRowReverse;
      } else if (v.text == "column") {
        out.flex_direction = FlexDirection::kColumn;
      } else if (v.text == "column-reverse") {
        out.flex_direction = FlexDirection::kColumnReverse;
      } else {
        out.flex_direction = FlexDirection::kRow;
      }
    }
  }

  // flex-wrap (flex container).
  if (const css::Declaration* d = find("flex-wrap")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "wrap") {
        out.flex_wrap = FlexWrap::kWrap;
      } else if (v.text == "wrap-reverse") {
        out.flex_wrap = FlexWrap::kWrapReverse;
      } else {
        out.flex_wrap = FlexWrap::kNoWrap;
      }
    }
  }

  // justify-content (flex container).
  if (const css::Declaration* d = find("justify-content")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "flex-end") {
        out.justify_content = JustifyContent::kFlexEnd;
      } else if (v.text == "center") {
        out.justify_content = JustifyContent::kCenter;
      } else if (v.text == "space-between") {
        out.justify_content = JustifyContent::kSpaceBetween;
      } else if (v.text == "space-around") {
        out.justify_content = JustifyContent::kSpaceAround;
      } else if (v.text == "space-evenly") {
        out.justify_content = JustifyContent::kSpaceEvenly;
      } else {
        out.justify_content = JustifyContent::kFlexStart;
      }
    }
  }

  // align-items (flex container; CSS initial value is stretch).
  if (const css::Declaration* d = find("align-items")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "flex-start") {
        out.align_items = AlignItems::kFlexStart;
      } else if (v.text == "flex-end") {
        out.align_items = AlignItems::kFlexEnd;
      } else if (v.text == "center") {
        out.align_items = AlignItems::kCenter;
      } else if (v.text == "baseline") {
        out.align_items = AlignItems::kBaseline;
      } else {
        out.align_items = AlignItems::kStretch;
      }
    }
  }

  // align-content (flex container; used with multiple lines).
  if (const css::Declaration* d = find("align-content")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "flex-start") {
        out.align_content = AlignContent::kFlexStart;
      } else if (v.text == "flex-end") {
        out.align_content = AlignContent::kFlexEnd;
      } else if (v.text == "center") {
        out.align_content = AlignContent::kCenter;
      } else if (v.text == "space-between") {
        out.align_content = AlignContent::kSpaceBetween;
      } else if (v.text == "space-around") {
        out.align_content = AlignContent::kSpaceAround;
      } else {
        out.align_content = AlignContent::kStretch;
      }
    }
  }

  // flex-grow (flex item).
  if (const css::Declaration* d = find("flex-grow")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      out.flex_grow = std::max(0.0f, v.number);
    }
  }

  // flex-shrink (flex item).
  if (const css::Declaration* d = find("flex-shrink")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      out.flex_shrink = std::max(0.0f, v.number);
    }
  }

  // flex-basis (flex item; auto => content-based).
  if (const css::Declaration* d = find("flex-basis")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword && v.text == "auto") {
      out.flex_basis = std::nullopt;
    } else if (const std::optional<SizeSpec> spec = ParseSize(d->value, size_ctx)) {
      out.flex_basis = spec.value();
    }
  }

  // flex shorthand: [<'flex-grow'> <'flex-shrink'>? || <'flex-basis'>]
  // (CSS Flexbox 1 §7.1).  Omitted components reset to their initial values:
  // grow=1, shrink=1, basis=auto.
  if (const css::Declaration* d = find("flex")) {
    const std::vector<std::string> parts = SplitWhitespace(d->value);
    auto parse_number = [](const std::string& s) -> std::optional<float> {
      const css::CssValue v = css::ParseCssValue(s);
      if (v.type == css::CssValue::Type::kNumber) {
        return std::max(0.0f, v.number);
      }
      return std::nullopt;
    };
    // Reset to initial values first so omitted components are restored.
    out.flex_grow = 1;
    out.flex_shrink = 1;
    out.flex_basis = std::nullopt; // auto

    if (parts.size() == 1 && parts[0] == "none") {
      // none = 0 0 auto
      out.flex_grow = 0;
      out.flex_shrink = 0;
    } else if (parts.size() == 1 && parts[0] == "auto") {
      // auto = 1 1 auto (already the reset values)
    } else if (parts.size() == 1 && parts[0] == "initial") {
      // initial = 0 1 auto
      out.flex_grow = 0;
    } else if (parts.size() == 1) {
      // flex: <grow> == flex: <grow> 1 0
      if (const std::optional<float> g = parse_number(parts[0])) {
        out.flex_grow = g.value();
        out.flex_shrink = 1;
        out.flex_basis = SizeSpec{};
      }
    } else if (parts.size() >= 2) {
      // First component is grow (a number); a non-number second is basis.
      std::size_t next = 1;
      if (const std::optional<float> g = parse_number(parts[0])) {
        out.flex_grow = g.value();
      } else {
        // grow must be a number; otherwise the shorthand is invalid.
        next = parts.size();
      }
      if (next < parts.size()) {
        if (const std::optional<float> s = parse_number(parts[next])) {
          out.flex_shrink = s.value();
          ++next;
        }
      }
      // A remaining component that is a length is the basis.  If the list is
      // exhausted after grow/shrink, the omitted basis is 0.
      if (next < parts.size()) {
        const std::string& basis = parts[next];
        if (basis != "auto") {
          if (const std::optional<SizeSpec> spec = ParseSize(basis, size_ctx)) {
            out.flex_basis = spec.value();
          }
        } else {
          out.flex_basis = std::nullopt;
        }
      } else if (parts.size() >= 2 && parse_number(parts[0]).has_value()) {
        // Two or more components with no length: basis resolves to 0.
        out.flex_basis = SizeSpec{};
      }
    }
  }

  // order (flex item; CSS Flexbox 1 §5.4).  Items are laid out in ascending
  // order; equal values keep document order.
  if (const css::Declaration* d = find("order")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      out.order = static_cast<int>(v.number);
    }
  }

  // z-index (CSS 2.1 §9.9): an integer, or "auto" (which resets to auto).
  // Only positioned elements take part in the stacking order the painter uses.
  if (const css::Declaration* d = find("z-index")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber) {
      out.z_index = static_cast<int>(v.number);
    } else {
      out.z_index.reset(); // auto / invalid
    }
  }

  // align-self (flex item; CSS Flexbox 1 §8.3).  Overrides the container's
  // align-items for this item; "auto" falls back to the container.
  if (const css::Declaration* d = find("align-self")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "auto") {
        out.align_self = std::nullopt;
      } else if (v.text == "flex-start") {
        out.align_self = AlignItems::kFlexStart;
      } else if (v.text == "flex-end") {
        out.align_self = AlignItems::kFlexEnd;
      } else if (v.text == "center") {
        out.align_self = AlignItems::kCenter;
      } else if (v.text == "baseline") {
        out.align_self = AlignItems::kBaseline;
      } else {
        out.align_self = AlignItems::kStretch;
      }
    }
  }

  // gap (row-gap / column-gap / shorthand).  The shorthand is applied first
  // so an explicit longhand declared later overrides its component.
  auto parse_gap = [&](const std::string& text) -> float {
    if (const std::optional<SizeSpec> spec = ParseSize(text, size_ctx)) {
      return spec.value().value;
    }
    return 0.0f;
  };
  // Legacy aliases of the gap properties (CSS Box Alignment 3 §8: grid-gap,
  // grid-row-gap and grid-column-gap alias gap, row-gap and column-gap).  They
  // are applied before the modern properties so a modern declaration wins when
  // both appear; real pages (bilibili's recommendation grid) still use
  // `grid-gap`.
  if (const css::Declaration* d = find("grid-gap")) {
    const std::vector<std::string> parts = SplitWhitespace(d->value);
    if (parts.size() >= 2) {
      out.row_gap = parse_gap(parts[0]);
      out.column_gap = parse_gap(parts[1]);
    } else if (parts.size() == 1) {
      out.row_gap = out.column_gap = parse_gap(parts[0]);
    }
  }
  if (const css::Declaration* d = find("grid-row-gap")) {
    out.row_gap = parse_gap(d->value);
  }
  if (const css::Declaration* d = find("grid-column-gap")) {
    out.column_gap = parse_gap(d->value);
  }
  if (const css::Declaration* d = find("gap")) {
    const std::vector<std::string> parts = SplitWhitespace(d->value);
    if (parts.size() >= 2) {
      out.row_gap = parse_gap(parts[0]);
      out.column_gap = parse_gap(parts[1]);
    } else if (parts.size() == 1) {
      out.row_gap = out.column_gap = parse_gap(parts[0]);
    }
  }
  if (const css::Declaration* d = find("row-gap")) {
    out.row_gap = parse_gap(d->value);
  }
  if (const css::Declaration* d = find("column-gap")) {
    out.column_gap = parse_gap(d->value);
  }

  // Grid (CSS Grid Layout 1).  Track templates, named lines, template areas,
  // auto flow and item placement.
  if (const css::Declaration* d = find("grid-template-columns")) {
    const ParsedGridTrackList cols = ParseGridTrackList(d->value, size_ctx);
    out.grid_template_columns = cols.tracks;
    out.grid_column_lines = cols.lines;
  }
  if (const css::Declaration* d = find("grid-template-rows")) {
    const ParsedGridTrackList rows = ParseGridTrackList(d->value, size_ctx);
    out.grid_template_rows = rows.tracks;
    out.grid_row_lines = rows.lines;
  }
  if (const css::Declaration* d = find("grid-template-areas")) {
    out.grid_template_areas = ParseGridTemplateAreas(d->value);
  }
  if (const css::Declaration* d = find("grid-auto-flow")) {
    out.grid_auto_flow = ParseGridAutoFlow(d->value);
  }
  if (const css::Declaration* d = find("grid-area")) {
    ParseGridArea(
        d->value, out.grid_row_start, out.grid_column_start, out.grid_row_end, out.grid_column_end);
  }
  if (const css::Declaration* d = find("grid-column")) {
    ParseGridPlacementShorthand(d->value, out.grid_column_start, out.grid_column_end);
  }
  if (const css::Declaration* d = find("grid-row")) {
    ParseGridPlacementShorthand(d->value, out.grid_row_start, out.grid_row_end);
  }
  if (const css::Declaration* d = find("grid-column-start")) {
    ParseGridLine(d->value, out.grid_column_start);
  }
  if (const css::Declaration* d = find("grid-column-end")) {
    ParseGridLine(d->value, out.grid_column_end);
  }
  if (const css::Declaration* d = find("grid-row-start")) {
    ParseGridLine(d->value, out.grid_row_start);
  }
  if (const css::Declaration* d = find("grid-row-end")) {
    ParseGridLine(d->value, out.grid_row_end);
  }

  // position.
  if (const css::Declaration* d = find("position")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "relative") {
        out.position = Position::kRelative;
      } else if (v.text == "absolute") {
        out.position = Position::kAbsolute;
      } else if (v.text == "fixed") {
        out.position = Position::kFixed;
      }
    }
  }

  // float (CSS 2.2 §9.5): left / right / none.
  if (const css::Declaration* d = find("float")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "left") {
        out.floating = Float::kLeft;
      } else if (v.text == "right") {
        out.floating = Float::kRight;
      }
    }
  }

  // clear (CSS 2.2 §9.5.2): none / left / right / both.
  if (const css::Declaration* d = find("clear")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "left") {
        out.clear = Clear::kLeft;
      } else if (v.text == "right") {
        out.clear = Clear::kRight;
      } else if (v.text == "both") {
        out.clear = Clear::kBoth;
      }
    }
  }

  // appearance (CSS-UI-4 §7.2): none / auto / button.  Other compat values
  // (checkbox, radio, textfield, ...) are not implemented; the declaration
  // is ignored and the computed value stays at the initial value (none).
  if (const css::Declaration* d = find("appearance")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "none") {
        out.appearance = Appearance::kNone;
      } else if (v.text == "auto") {
        out.appearance = Appearance::kAuto;
      } else if (v.text == "button") {
        out.appearance = Appearance::kButton;
      }
    }
  }

  // box-sizing (CSS-UI-3 §6): content-box (initial) / border-box.  Unknown
  // values are ignored (stay at the initial value).
  if (const css::Declaration* d = find("box-sizing")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword && v.text == "border-box") {
      out.box_sizing = BoxSizing::kBorderBox;
    }
  }

  // white-space (CSS Text 3 §3): normal (initial) / nowrap / pre / pre-wrap /
  // pre-line.  Layout honors normal and nowrap; the pre* values are parsed
  // but treated as normal (documented limitation).
  if (const css::Declaration* d = find("white-space")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "nowrap") {
        out.white_space = WhiteSpace::kNowrap;
      } else if (v.text == "pre") {
        out.white_space = WhiteSpace::kPre;
      } else if (v.text == "pre-wrap") {
        out.white_space = WhiteSpace::kPreWrap;
      } else if (v.text == "pre-line") {
        out.white_space = WhiteSpace::kPreLine;
      }
    }
  }

  // overflow (CSS Overflow 3): visible (initial) / hidden / auto / scroll.
  // The computed pair is stored on one axis for simplicity; auto/scroll are
  // treated as hidden (they clip, but no scrollable overflow is exposed).
  if (const css::Declaration* d = find("overflow")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kKeyword) {
      if (v.text == "hidden") {
        out.overflow = Overflow::kHidden;
      } else if (v.text == "auto") {
        out.overflow = Overflow::kAuto;
      } else if (v.text == "scroll") {
        out.overflow = Overflow::kScroll;
      }
    }
  }

  // width / height.
  if (const css::Declaration* d = find("zoom")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kNumber && v.number > 0) {
      out.zoom = v.number;
    }
  }
  // opacity (CSS Color 4 §3.2): a number or a percentage, clamped to [0, 1].
  // NOT inherited; paint composites the element's subtree as one group (see
  // the painter's group commands).
  if (const css::Declaration* d = find("opacity")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    std::optional<float> alpha;
    if (v.type == css::CssValue::Type::kNumber) {
      alpha = v.number;
    } else if (v.type == css::CssValue::Type::kLength && v.is_percent) {
      alpha = v.value / 100.0f;
    }
    if (alpha.has_value()) {
      out.opacity = std::min(1.0f, std::max(0.0f, *alpha));
    }
  }
  if (const css::Declaration* d = find("width")) {
    // `width: fit-content` is a <width> keyword (CSS Sizing 3); height keeps
    // rejecting it (NOT IMPLEMENTED there).
    out.width = ParseSize(d->value, size_ctx, /*allow_fit_content=*/true);
  }
  if (const css::Declaration* d = find("height")) {
    out.height = ParseSize(d->value, size_ctx);
  }

  // min-width / min-height / max-width / max-height (CSS 2.2 §10.4).
  // A max value of "none" means "no constraint" (nullopt); "auto" is invalid
  // for these properties and is treated as no constraint.
  auto parse_bounds = [&](const char* name) -> std::optional<SizeSpec> {
    if (const css::Declaration* d = find(name)) {
      const css::CssValue v = css::ParseCssValue(d->value);
      if (v.type == css::CssValue::Type::kKeyword && v.text == "none") {
        return std::nullopt;
      }
      return ParseSize(d->value, size_ctx);
    }
    return std::nullopt;
  };
  out.min_width = parse_bounds("min-width");
  out.max_width = parse_bounds("max-width");
  out.min_height = parse_bounds("min-height");
  out.max_height = parse_bounds("max-height");

  // margin / padding.
  // Each margin side also tracks whether the value was "auto" (only legal for
  // margins).  Auto margins resolve to 0 in normal flow; flex layout uses the
  // flag to distribute free space (CSS Flexbox 1 §8.1).
  //
  // A shorthand expands to its longhands at the shorthand's own cascade
  // priority (CSS Cascade 5 §6.1): `margin` must not overwrite a
  // `margin-top` that won with higher specificity, a later source position
  // or !important.  The winners map keeps only the final declaration per
  // property name, so the shorthand's priority is compared against each
  // longhand winner here rather than by applying the shorthand blindly.
  struct DeclPriority
  {
    int rank;
    css::Specificity specificity;
    int order;
  };
  const auto property_priority = [&](std::string_view property) -> std::optional<DeclPriority> {
    const auto it = winners.find(std::string(property));
    if (it == winners.end()) {
      return std::nullopt;
    }
    return DeclPriority{cascade_rank(it->second.declaration, it->second.author),
                        it->second.specificity,
                        it->second.order};
  };
  const auto outranks = [](const DeclPriority& lhs, const std::optional<DeclPriority>& rhs) {
    if (!rhs.has_value()) {
      return true;
    }
    if (lhs.rank != rhs->rank) {
      return lhs.rank > rhs->rank;
    }
    if (!(lhs.specificity == rhs->specificity)) {
      return rhs->specificity < lhs.specificity;
    }
    return lhs.order > rhs->order;
  };
  auto set_margin = [&](const char* name, SizeSpec& target, bool& auto_flag) {
    if (const css::Declaration* d = find(name)) {
      const css::CssValue v = css::ParseCssValue(d->value);
      if (v.type == css::CssValue::Type::kKeyword && v.text == "auto") {
        target = SizeSpec{};
        auto_flag = true;
      } else if (const std::optional<SizeSpec> spec = ParseSize(d->value, size_ctx)) {
        target = spec.value();
        auto_flag = false;
      }
    }
  };
  set_margin("margin-top", out.margin_top, out.margin_top_auto);
  set_margin("margin-right", out.margin_right, out.margin_right_auto);
  set_margin("margin-bottom", out.margin_bottom, out.margin_bottom_auto);
  set_margin("margin-left", out.margin_left, out.margin_left_auto);
  auto set_padding = [&](const char* name, SizeSpec& target) {
    if (const css::Declaration* d = find(name)) {
      if (const std::optional<SizeSpec> spec = ParseSize(d->value, size_ctx)) {
        target = spec.value();
      }
    }
  };
  set_padding("padding-top", out.padding_top);
  set_padding("padding-right", out.padding_right);
  set_padding("padding-bottom", out.padding_bottom);
  set_padding("padding-left", out.padding_left);

  if (const css::Declaration* d = find("margin")) {
    const DeclPriority shorthand = *property_priority("margin");
    std::array<SizeSpec, 4> sides = {
        out.margin_top, out.margin_right, out.margin_bottom, out.margin_left};
    std::array<bool, 4> auto_flags = {
        out.margin_top_auto, out.margin_right_auto, out.margin_bottom_auto, out.margin_left_auto};
    ApplyMarginShorthand(d->value, size_ctx, sides, auto_flags);
    std::array<SizeSpec*, 4> targets = {
        &out.margin_top, &out.margin_right, &out.margin_bottom, &out.margin_left};
    std::array<bool*, 4> auto_targets = {&out.margin_top_auto,
                                         &out.margin_right_auto,
                                         &out.margin_bottom_auto,
                                         &out.margin_left_auto};
    static constexpr std::array<const char*, 4> kNames = {
        "margin-top", "margin-right", "margin-bottom", "margin-left"};
    for (std::size_t side = 0; side < targets.size(); ++side) {
      if (outranks(shorthand, property_priority(kNames[side]))) {
        *targets[side] = sides[side];
        *auto_targets[side] = auto_flags[side];
      }
    }
  }
  if (const css::Declaration* d = find("padding")) {
    const DeclPriority shorthand = *property_priority("padding");
    std::array<SizeSpec, 4> sides = {
        out.padding_top, out.padding_right, out.padding_bottom, out.padding_left};
    ApplyBoxShorthand(d->value, size_ctx, sides);
    std::array<SizeSpec*, 4> targets = {
        &out.padding_top, &out.padding_right, &out.padding_bottom, &out.padding_left};
    static constexpr std::array<const char*, 4> kNames = {
        "padding-top", "padding-right", "padding-bottom", "padding-left"};
    for (std::size_t side = 0; side < targets.size(); ++side) {
      if (outranks(shorthand, property_priority(kNames[side]))) {
        *targets[side] = sides[side];
      }
    }
  }

  // borders.
  auto set_border_side = [&](std::string_view side, SizeSpec& width) {
    const std::string suffix(side);
    if (const css::Declaration* d = find(std::string("border-") + suffix + "-width")) {
      if (const std::optional<SizeSpec> spec = ParseSize(d->value, size_ctx)) {
        width = spec.value();
      }
    }
    if (const css::Declaration* d = find(std::string("border-") + suffix)) {
      float w = 0;
      std::optional<css::Color> color;
      BorderStyle style = BorderStyle::kNone;
      ParseBorderValue(d->value, size_ctx, w, color, style);
      // A present shorthand always sets the width, including 0: `border: none`
      // must clear a UA border rather than leave the previous width in place.
      width.value = w;
      width.percent = false;
      if (color.has_value()) {
        out.border_color = color;
      }
      if (style != BorderStyle::kNone) {
        out.border_style = style;
      }
    }
  };
  set_border_side("top", out.border_top);
  set_border_side("right", out.border_right);
  set_border_side("bottom", out.border_bottom);
  set_border_side("left", out.border_left);

  if (const css::Declaration* d = find("border-width")) {
    float w = 0;
    std::optional<css::Color> color;
    BorderStyle style = BorderStyle::kNone;
    ParseBorderValue(d->value, size_ctx, w, color, style);
    out.border_top.value = out.border_right.value = out.border_bottom.value =
        out.border_left.value = w;
    out.border_top.percent = out.border_right.percent = out.border_bottom.percent =
        out.border_left.percent = false;
  }
  if (const css::Declaration* d = find("border-color")) {
    if (const std::optional<css::Color> color = css::ParseColor(d->value)) {
      out.border_color = color;
    }
  }
  if (const css::Declaration* d = find("border")) {
    float w = 0;
    std::optional<css::Color> color;
    BorderStyle style = BorderStyle::kNone;
    ParseBorderValue(d->value, size_ctx, w, color, style);
    out.border_top.value = out.border_right.value = out.border_bottom.value =
        out.border_left.value = w;
    out.border_top.percent = out.border_right.percent = out.border_bottom.percent =
        out.border_left.percent = false;
    if (color.has_value()) {
      out.border_color = color;
    }
    // Always record the style, including `none`: the shorthand resets it, and
    // a UA default border must be clearable by author `border: none`.
    out.border_style = style;
  }

  if (const css::Declaration* d = find("border-style")) {
    // The engine models one border style for all four sides (see
    // ComputedStyle::border_style); a 1-4 value list is collapsed onto the
    // first recognised keyword.  Applied after `border` because declaration
    // order inside a block is not preserved here.
    for (const std::string& part : SplitWhitespace(d->value)) {
      if (part == "none") {
        out.border_style = BorderStyle::kNone;
        break;
      }
      if (part == "solid") {
        out.border_style = BorderStyle::kSolid;
        break;
      }
      if (part == "dashed") {
        out.border_style = BorderStyle::kDashed;
        break;
      }
      if (part == "dotted") {
        out.border_style = BorderStyle::kDotted;
        break;
      }
    }
  }

  // background.
  // background.  `background-image` supplies the first url(...) in the value;
  // `background-color` / `background` supply the color.  A `background`
  // shorthand may carry both (e.g. `background: url(x) #555`).
  const auto extract_url = [](std::string_view v) -> std::optional<std::string> {
    const std::size_t p = v.find("url(");
    if (p == std::string_view::npos) {
      return std::nullopt;
    }
    std::size_t start = p + 4;
    while (start < v.size() && (v[start] == ' ' || v[start] == '\t')) {
      ++start;
    }
    if (start < v.size() && (v[start] == '"' || v[start] == '\'')) {
      const char quote = v[start];
      ++start;
      const std::size_t end = v.find(quote, start);
      if (end == std::string_view::npos) {
        return std::nullopt;
      }
      return std::string(v.substr(start, end - start));
    }
    const std::size_t end = v.find(')', start);
    if (end == std::string_view::npos) {
      return std::nullopt;
    }
    std::size_t e = end;
    while (e > start && (v[e - 1] == ' ' || v[e - 1] == '\t')) {
      --e;
    }
    return std::string(v.substr(start, e - start));
  };
  // CSS Values §4.5.1: relative URLs use the winning declaration's sheet
  // (including its redirects). Resolve after var() substitution and leave
  // the authored declaration untouched for CSSOM.
  const auto background_url =
      [&](const css::Declaration& declaration) -> std::optional<std::string> {
    auto source = extract_url(declaration.value);
    if (!source || source->empty()) {
      return std::nullopt;
    }
    const auto* sheet = winners.at(declaration.property).sheet;
    if (sheet == nullptr || sheet->base_url.empty() || source->front() == '#') {
      return source;
    }
    const auto base = url::Url::Parse(sheet->base_url);
    if (!base) {
      return std::nullopt;
    }
    const auto resolved = url::Url::Parse(*source, base.value());
    if (!resolved) {
      return std::nullopt;
    }
    return resolved.value().Serialize();
  };
  if (const css::Declaration* d = find("background-color")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kColor) {
      out.background_color = v.color;
    }
  }
  // background-clip list for gradient layers (the -webkit- alias is accepted
  // because real sites still write it).  Values map to layers in declaration
  // order; `text` and unknown values drop that layer (clipping a gradient to
  // glyph outlines is NOT IMPLEMENTED).
  std::vector<std::optional<LinearGradient::Clip>> background_clip_list;
  const css::Declaration* clip_decl = find("background-clip");
  if (clip_decl == nullptr) {
    clip_decl = find("-webkit-background-clip");
  }
  if (clip_decl != nullptr) {
    background_clip_list = internal::ParseBackgroundClipList(clip_decl->value);
  }
  if (const css::Declaration* d = find("background-image")) {
    // background-image is a list property: the declaration replaces all
    // gradient layers even when it only contains a url() or `none`.
    out.background_gradients.clear();
    internal::AppendLinearGradientLayers(d->value, background_clip_list, out.background_gradients);
    if (std::optional<std::string> url = background_url(*d)) {
      out.background_image = std::move(url);
    }
  }
  // background-repeat / background-position.  Real pages build section
  // backdrops from 1px-wide gradient strips tiled with `repeat-x`
  // (news.cctv.com) and place banners with `no-repeat center top`; without
  // the repeat flags the painter stretched a single pixel across the whole
  // box and painted entire sections a flat smeared color.
  //
  // Tokenizes a background declaration value: url(...) payloads are removed
  // (a file name may contain keyword substrings), the text is lowercased and
  // split on whitespace; scanning stops at the first comma (only the first
  // background layer is modelled).
  const auto background_tokens = [](std::string_view value) {
    std::string cleaned = base::ToLower(SplitTopLevelCommas(value).front());
    std::replace_if(
        cleaned.begin(), cleaned.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
    std::vector<std::string> tokens;
    for (const auto part : SplitWhitespaceTopLevel(cleaned)) {
      if (!part.starts_with("url(")) {
        tokens.emplace_back(part);
      }
    }
    return tokens;
  };
  // repeat | repeat-x | repeat-y | no-repeat | repeat no-repeat (x then y).
  const auto apply_background_repeat = [&](std::string_view value, bool from_shorthand) {
    std::vector<std::string> axis_tokens;
    for (const std::string& token : background_tokens(value)) {
      if (token == "repeat-x") {
        out.background_repeat_x = true;
        out.background_repeat_y = false;
        return true;
      }
      if (token == "repeat-y") {
        out.background_repeat_x = false;
        out.background_repeat_y = true;
        return true;
      }
      if (token == "repeat" || token == "no-repeat") {
        axis_tokens.push_back(token);
      }
    }
    if (axis_tokens.empty()) {
      if (from_shorthand) {
        out.background_repeat_x = true; // shorthand resets the whole family
        out.background_repeat_y = true;
      }
      return false;
    }
    const bool x = axis_tokens[0] == "repeat";
    const bool y = axis_tokens.size() > 1 ? axis_tokens[1] == "repeat" : x;
    out.background_repeat_x = x;
    out.background_repeat_y = y;
    return true;
  };
  // CSS Backgrounds §2.6, one- and two-value positions. A missing
  // second component defaults to center. A shorthand with no position
  // instead resets both axes to their initial 0% value.
  const auto apply_background_position = [&](std::string_view value, bool from_shorthand) {
    struct Axis
    {
      float fraction = 0.5F;
      float offset = 0;
    };
    Axis x, y;
    bool have_x = false;
    bool have_y = false;
    for (const auto& word : background_tokens(value)) {
      if (have_x && have_y)
        break;
      const auto slash = word.find('/');
      const auto token = word.substr(0, slash);
      if (token == "top" || token == "bottom") {
        y.fraction = token == "bottom" ? 1.0F : 0.0F;
        have_y = true;
      } else if (token == "left" || token == "right") {
        if (have_x) {
          y = x;
          have_y = true;
        }
        x = {token == "right" ? 1.0F : 0.0F, 0};
        have_x = true;
      } else {
        std::optional<Axis> axis;
        if (token == "center") {
          axis = Axis{};
        } else if (auto spec = ParseSize(token, size_ctx); spec && !spec->is_extremum) {
          if (spec->is_calc) {
            axis = Axis{spec->calc.percent / 100.0F, spec->calc.offset};
          } else if (spec->percent) {
            axis = Axis{spec->value / 100.0F, 0};
          } else if (const auto v = css::ParseCssValue(token);
                     v.type == css::CssValue::Type::kLength || v.number == 0) {
            axis = Axis{0, spec->value};
          }
        }
        if (axis && std::isfinite(axis->fraction) && std::isfinite(axis->offset)) {
          if (!have_x) {
            x = *axis;
            have_x = true;
          } else {
            y = *axis;
            have_y = true;
          }
        }
      }
      if (slash != std::string::npos)
        break; // background-size follows
    }
    if (!have_x && !have_y) {
      if (!from_shorthand)
        return;
      x = y = {0, 0};
    }
    out.background_position_x = x.fraction;
    out.background_position_y = y.fraction;
    out.background_offset_x = x.offset;
    out.background_offset_y = y.offset;
  };
  if (const css::Declaration* d = find("background-repeat")) {
    (void)apply_background_repeat(d->value, /*from_shorthand=*/false);
  }
  if (const css::Declaration* d = find("background-position")) {
    apply_background_position(d->value, /*from_shorthand=*/false);
  }
  if (const css::Declaration* d = find("background")) {
    const css::CssValue v = css::ParseCssValue(d->value);
    if (v.type == css::CssValue::Type::kColor) {
      out.background_color = v.color;
    } else {
      // `background: #f5f5f5 url(...) repeat-x left top` — the color is one
      // token among many and ParseCssValue only yields kColor when the whole
      // value is a single color.  Hex tokens cover the shorthand form real
      // sites use (news.cctv.com's section backdrops); rgb()/named colors in
      // mixed shorthand lists stay unsupported.
      for (const std::string& token : background_tokens(d->value)) {
        if (!token.empty() && token[0] == '#') {
          const css::CssValue token_value = css::ParseCssValue(token);
          if (token_value.type == css::CssValue::Type::kColor) {
            out.background_color = token_value.color;
          }
          break;
        }
      }
    }
    if (std::optional<std::string> url = background_url(*d)) {
      out.background_image = std::move(url);
    }
    // Gradient layers are part of background-image.  The shorthand always
    // resets the whole list; per-layer `padding-box`/`border-box`/
    // `content-box` keywords set background-clip for that layer.  A layer
    // clipped to text (or carrying no supported gradient function) is dropped.
    out.background_gradients.clear();
    for (const std::string_view layer : internal::SplitTopLevelCommas(d->value)) {
      std::optional<LinearGradient> gradient = internal::ParseLinearGradientLayer(layer);
      if (!gradient.has_value()) {
        continue;
      }
      const internal::BackgroundLayerClip layer_clip = internal::ParseBackgroundLayerClip(layer);
      if (layer_clip.specified && !layer_clip.clip.has_value()) {
        continue; // background-clip: text is NOT IMPLEMENTED
      }
      gradient->clip = layer_clip.clip.value_or(LinearGradient::Clip::kBorderBox);
      out.background_gradients.push_back(std::move(*gradient));
    }
    // The shorthand sets the whole background family: absent keywords reset
    // repeat/position to their initial values.
    const auto shorthand = *property_priority("background");
    if (outranks(shorthand, property_priority("background-repeat"))) {
      (void)apply_background_repeat(d->value, /*from_shorthand=*/true);
    }
    if (outranks(shorthand, property_priority("background-position"))) {
      apply_background_position(d->value, /*from_shorthand=*/true);
    }
  }

  // aspect-ratio (CSS Box Sizing 4): "1", "16 / 9" or "1 / 1" (single number
  // means N / 1).  Stored as the width/height ratio.
  if (const css::Declaration* d = find("aspect-ratio")) {
    std::string cleaned;
    cleaned.reserve(d->value.size());
    for (const char c : d->value) {
      if (c != ' ' && c != '\t') {
        cleaned.push_back(c);
      }
    }
    const std::size_t slash = cleaned.find('/');
    float w = 0;
    float h = 1;
    bool ok = false;
    if (slash == std::string::npos) {
      const css::CssValue v = css::ParseCssValue(cleaned);
      if (v.type == css::CssValue::Type::kNumber) {
        w = v.number;
        ok = true;
      }
    } else {
      const css::CssValue v1 = css::ParseCssValue(cleaned.substr(0, slash));
      const css::CssValue v2 = css::ParseCssValue(cleaned.substr(slash + 1));
      if (v1.type == css::CssValue::Type::kNumber && v2.type == css::CssValue::Type::kNumber) {
        w = v1.number;
        h = v2.number;
        ok = true;
      }
    }
    if (ok && w > 0 && h > 0) {
      out.aspect_ratio = w / h;
    }
  }

  // border-radius (CSS Backgrounds and Borders 3 §5): a single radius for
  // all corners (length or percentage; 1-4 value / elliptical variants are
  // not implemented).  `inherit` copies the parent's computed radius: real
  // pages use `border-radius: inherit` on overlay elements (baidu.com's
  // search-box border/gradient layer) and the generic CSS-wide keyword pass
  // does not resolve non-inherited properties.
  if (const css::Declaration* d = find("border-radius")) {
    if (d->value == "inherit") {
      out.border_radius = inherited.border_radius;
    } else if (const std::optional<SizeSpec> spec = ParseSize(d->value, size_ctx)) {
      out.border_radius = spec.value();
    }
  }

  // box-shadow (CSS Backgrounds 3 §7.2.1): a comma-separated list of outer
  // shadows, each `[<length>{2,4} <color>?]` (the color may come first).
  // Runs after `color` so the default currentColor is the element's own.
  if (const css::Declaration* d = find("box-shadow")) {
    out.box_shadows.clear();
    // em/vw lengths fold to px at parse time; percentages are not legal in a
    // shadow and invalidate the declaration, as does `inset` (not modelled).
    const auto length = [&](std::string_view text) -> std::optional<float> {
      const std::optional<SizeSpec> spec = ParseSize(std::string(text), size_ctx);
      if (!spec.has_value() || spec->percent || spec->is_extremum || spec->is_clamp ||
          (spec->is_calc && spec->calc.percent != 0)) {
        return std::nullopt;
      }
      return ResolveSpec(spec.value(), 0);
    };
    std::vector<BoxShadow> shadows;
    bool valid = base::ToLower(std::string(base::Trim(d->value))) != "none";
    for (std::string_view part : SplitTopLevelCommas(d->value)) {
      if (!valid) {
        break;
      }
      BoxShadow shadow;
      shadow.color = out.color.value_or(css::Color{0, 0, 0, 255});
      int lengths = 0;
      for (std::string_view token : SplitWhitespaceTopLevel(part)) {
        const std::string lower = base::ToLower(std::string(token));
        if (lower == "inset") {
          valid = false; // inset shadows are not modelled
          break;
        }
        if (lower == "currentcolor") {
          shadow.color = out.color.value_or(css::Color{0, 0, 0, 255});
          continue;
        }
        if (const std::optional<css::Color> color = css::ParseColor(token)) {
          shadow.color = color.value();
          continue;
        }
        const std::optional<float> px = length(token);
        if (!px.has_value() || lengths >= 4) {
          valid = false;
          break;
        }
        switch (lengths) {
        case 0:
          shadow.offset_x = px.value();
          break;
        case 1:
          shadow.offset_y = px.value();
          break;
        case 2:
          shadow.blur = px.value();
          break;
        default:
          shadow.spread = px.value();
          break;
        }
        ++lengths;
      }
      if (lengths < 2 || shadow.blur < 0) {
        valid = false;
      }
      if (valid) {
        shadows.push_back(shadow);
      }
    }
    if (valid) {
      out.box_shadows = std::move(shadows);
    }
  }

  // offsets.  Percentages / calc / min/max/clamp are kept as SizeSpec and
  // resolved against the containing block at layout time.
  auto set_offset = [&](const char* name, SizeSpec& target, bool& auto_flag) {
    if (const css::Declaration* d = find(name)) {
      const css::CssValue v = css::ParseCssValue(d->value);
      if (v.type == css::CssValue::Type::kKeyword && v.text == "auto") {
        target = SizeSpec{};
        auto_flag = true;
      } else if (const std::optional<SizeSpec> spec = ParseSize(d->value, size_ctx)) {
        target = spec.value();
        auto_flag = false;
      }
    }
  };
  set_offset("left", out.left, out.left_auto);
  set_offset("top", out.top, out.top_auto);
  set_offset("right", out.right, out.right_auto);
  set_offset("bottom", out.bottom, out.bottom_auto);

  // Store and recurse.
  styles_[&element] = out;
  for (dom::Node* child : element.ChildNodes()) {
    if (child->node_type() != dom::NodeType::kElement) {
      continue;
    }
    ComputeElement(*static_cast<dom::Element*>(child), out, root_font_size);
  }
}

} // namespace neko::style
