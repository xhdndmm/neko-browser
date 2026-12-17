#include "neko/html/parser.h"

#include "neko/base/string_util.h"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace neko::html {
namespace {

// The three namespaces the HTML parser creates elements in (WHATWG "HTML
// namespace", "SVG namespace", "MathML namespace").
constexpr std::string_view kHtmlNamespace = "http://www.w3.org/1999/xhtml";
constexpr std::string_view kSvgNamespace = "http://www.w3.org/2000/svg";
constexpr std::string_view kMathMlNamespace = "http://www.w3.org/1998/Math/MathML";

bool IsAllWhitespace(std::string_view text)
{
  for (const char c : text) {
    if (!IsAsciiWhitespace(c)) {
      return false;
    }
  }
  return !text.empty();
}

bool IsHeadingTag(std::string_view tag)
{
  return tag == "h1" || tag == "h2" || tag == "h3" || tag == "h4" || tag == "h5" || tag == "h6";
}

// Elements in the WHATWG "formatting" category (13.2.4.3).
bool IsFormattingElement(std::string_view tag)
{
  return tag == "a" || tag == "b" || tag == "big" || tag == "code" || tag == "em" ||
         tag == "font" || tag == "i" || tag == "nobr" || tag == "s" || tag == "small" ||
         tag == "strike" || tag == "strong" || tag == "tt" || tag == "u";
}

// WHATWG 13.2.6: a MathML text integration point is a MathML mi, mo, mn, ms or
// mtext element.  Content inside one is parsed with the HTML rules.
bool IsMathMlTextIntegrationPoint(const dom::Element& element)
{
  if (element.namespace_uri() != kMathMlNamespace) {
    return false;
  }
  const std::string_view tag = element.tag_name();
  return tag == "mi" || tag == "mo" || tag == "mn" || tag == "ms" || tag == "mtext";
}

// WHATWG 13.2.6: an SVG foreignObject, desc or title element, or a MathML
// annotation-xml element whose encoding attribute is "text/html" or
// "application/xhtml+xml", is an HTML integration point.
bool IsHtmlIntegrationPoint(const dom::Element& element)
{
  const std::string_view tag = element.tag_name();
  if (element.namespace_uri() == kSvgNamespace) {
    return tag == "foreignObject" || tag == "desc" || tag == "title";
  }
  if (element.namespace_uri() == kMathMlNamespace && tag == "annotation-xml") {
    const std::optional<std::string_view> encoding = element.GetAttribute("encoding");
    if (!encoding.has_value()) {
      return false;
    }
    const std::string lowered = base::ToLower(encoding.value());
    return lowered == "text/html" || lowered == "application/xhtml+xml";
  }
  return false;
}

// "Adjust SVG tag names" (WHATWG 13.2.6.5): a start tag inside SVG whose name
// is one of the table's first-column entries is renamed to the second-column
// spelling.  The table is reproduced in full from the standard.
std::string_view AdjustSvgTagName(std::string_view name)
{
  using Entry = std::pair<std::string_view, std::string_view>;
  static constexpr auto kTable = std::to_array<Entry>({
      {"altglyph", "altGlyph"},
      {"altglyphdef", "altGlyphDef"},
      {"altglyphitem", "altGlyphItem"},
      {"animatecolor", "animateColor"},
      {"animatemotion", "animateMotion"},
      {"animatetransform", "animateTransform"},
      {"clippath", "clipPath"},
      {"feblend", "feBlend"},
      {"fecolormatrix", "feColorMatrix"},
      {"fecomponenttransfer", "feComponentTransfer"},
      {"fecomposite", "feComposite"},
      {"feconvolvematrix", "feConvolveMatrix"},
      {"fediffuselighting", "feDiffuseLighting"},
      {"fedisplacementmap", "feDisplacementMap"},
      {"fedistantlight", "feDistantLight"},
      {"fedropshadow", "feDropShadow"},
      {"feflood", "feFlood"},
      {"fefunca", "feFuncA"},
      {"fefuncb", "feFuncB"},
      {"fefuncg", "feFuncG"},
      {"fefuncr", "feFuncR"},
      {"fegaussianblur", "feGaussianBlur"},
      {"feimage", "feImage"},
      {"femerge", "feMerge"},
      {"femergenode", "feMergeNode"},
      {"femorphology", "feMorphology"},
      {"feoffset", "feOffset"},
      {"fepointlight", "fePointLight"},
      {"fespecularlighting", "feSpecularLighting"},
      {"fespotlight", "feSpotLight"},
      {"fetile", "feTile"},
      {"feturbulence", "feTurbulence"},
      {"foreignobject", "foreignObject"},
      {"glyphref", "glyphRef"},
      {"lineargradient", "linearGradient"},
      {"radialgradient", "radialGradient"},
      {"textpath", "textPath"},
  });
  for (const Entry& entry : kTable) {
    if (entry.first == name) {
      return entry.second;
    }
  }
  return name;
}

// "Adjust SVG attributes" (WHATWG 13.2.6.5): rename lowercased attribute
// names to their camelCase spelling.  Applied to the start tag token before
// the element is created.
void AdjustSvgAttributes(Token& token)
{
  using Entry = std::pair<std::string_view, std::string_view>;
  static constexpr auto kTable = std::to_array<Entry>({
      {"attributename", "attributeName"},
      {"attributetype", "attributeType"},
      {"basefrequency", "baseFrequency"},
      {"baseprofile", "baseProfile"},
      {"calcmode", "calcMode"},
      {"clippathunits", "clipPathUnits"},
      {"diffuseconstant", "diffuseConstant"},
      {"edgemode", "edgeMode"},
      {"filterunits", "filterUnits"},
      {"glyphref", "glyphRef"},
      {"gradienttransform", "gradientTransform"},
      {"gradientunits", "gradientUnits"},
      {"kernelmatrix", "kernelMatrix"},
      {"kernelunitlength", "kernelUnitLength"},
      {"keypoints", "keyPoints"},
      {"keysplines", "keySplines"},
      {"keytimes", "keyTimes"},
      {"lengthadjust", "lengthAdjust"},
      {"limitingconeangle", "limitingConeAngle"},
      {"markerheight", "markerHeight"},
      {"markerunits", "markerUnits"},
      {"markerwidth", "markerWidth"},
      {"maskcontentunits", "maskContentUnits"},
      {"maskunits", "maskUnits"},
      {"numoctaves", "numOctaves"},
      {"pathlength", "pathLength"},
      {"patterncontentunits", "patternContentUnits"},
      {"patterntransform", "patternTransform"},
      {"patternunits", "patternUnits"},
      {"pointsatx", "pointsAtX"},
      {"pointsaty", "pointsAtY"},
      {"pointsatz", "pointsAtZ"},
      {"preservealpha", "preserveAlpha"},
      {"preserveaspectratio", "preserveAspectRatio"},
      {"primitiveunits", "primitiveUnits"},
      {"refx", "refX"},
      {"refy", "refY"},
      {"repeatcount", "repeatCount"},
      {"repeatdur", "repeatDur"},
      {"requiredextensions", "requiredExtensions"},
      {"requiredfeatures", "requiredFeatures"},
      {"specularconstant", "specularConstant"},
      {"specularexponent", "specularExponent"},
      {"spreadmethod", "spreadMethod"},
      {"startoffset", "startOffset"},
      {"stddeviation", "stdDeviation"},
      {"stitchtiles", "stitchTiles"},
      {"surfacescale", "surfaceScale"},
      {"systemlanguage", "systemLanguage"},
      {"tablevalues", "tableValues"},
      {"targetx", "targetX"},
      {"targety", "targetY"},
      {"textlength", "textLength"},
      {"viewbox", "viewBox"},
      {"viewtarget", "viewTarget"},
      {"xchannelselector", "xChannelSelector"},
      {"ychannelselector", "yChannelSelector"},
      {"zoomandpan", "zoomAndPan"},
  });
  for (Attribute& attribute : token.attributes) {
    for (const Entry& entry : kTable) {
      if (attribute.name == entry.first) {
        attribute.name = std::string(entry.second);
        break;
      }
    }
  }
}

// "Adjust MathML attributes" (WHATWG 13.2.6.5): definitionurl -> definitionURL.
void AdjustMathMlAttributes(Token& token)
{
  for (Attribute& attribute : token.attributes) {
    if (attribute.name == "definitionurl") {
      attribute.name = "definitionURL";
    }
  }
}

// The start tags that break out of foreign content (WHATWG 13.2.6.5), plus a
// "font" start tag carrying any of color/face/size.
bool IsForeignContentBreakoutStartTag(const Token& token)
{
  static constexpr std::array<std::string_view, 44> kBreakout = {
      "b",      "big",  "blockquote", "body",  "br",   "center", "code",    "dd",   "div",
      "dl",     "dt",   "em",         "embed", "h1",   "h2",     "h3",      "h4",   "h5",
      "h6",     "head", "hr",         "i",     "img",  "li",     "listing", "menu", "meta",
      "nobr",   "ol",   "p",          "pre",   "ruby", "s",      "small",   "span", "strong",
      "strike", "sub",  "sup",        "table", "tt",   "u",      "ul",      "var",
  };
  for (const std::string_view tag : kBreakout) {
    if (token.name == tag) {
      return true;
    }
  }
  if (token.name == "font") {
    for (const Attribute& attribute : token.attributes) {
      if (attribute.name == "color" || attribute.name == "face" || attribute.name == "size") {
        return true;
      }
    }
  }
  return false;
}

// Elements in the WHATWG "special" category (used by the adoption agency).
bool IsSpecialElement(std::string_view tag)
{
  return tag == "address" || tag == "applet" || tag == "area" || tag == "article" ||
         tag == "aside" || tag == "base" || tag == "basefont" || tag == "bgsound" ||
         tag == "blockquote" || tag == "body" || tag == "br" || tag == "button" ||
         tag == "caption" || tag == "center" || tag == "col" || tag == "colgroup" || tag == "dd" ||
         tag == "details" || tag == "dir" || tag == "div" || tag == "dl" || tag == "dt" ||
         tag == "embed" || tag == "fieldset" || tag == "figcaption" || tag == "figure" ||
         tag == "footer" || tag == "form" || tag == "frame" || tag == "frameset" || tag == "h1" ||
         tag == "h2" || tag == "h3" || tag == "h4" || tag == "h5" || tag == "h6" || tag == "head" ||
         tag == "header" || tag == "hgroup" || tag == "hr" || tag == "html" || tag == "iframe" ||
         tag == "img" || tag == "input" || tag == "keygen" || tag == "li" || tag == "link" ||
         tag == "listing" || tag == "main" || tag == "marquee" || tag == "menu" || tag == "meta" ||
         tag == "nav" || tag == "noembed" || tag == "noframes" || tag == "noscript" ||
         tag == "object" || tag == "ol" || tag == "p" || tag == "param" || tag == "plaintext" ||
         tag == "pre" || tag == "script" || tag == "section" || tag == "select" ||
         tag == "source" || tag == "style" || tag == "summary" || tag == "table" ||
         tag == "tbody" || tag == "td" || tag == "template" || tag == "textarea" ||
         tag == "tfoot" || tag == "th" || tag == "thead" || tag == "title" || tag == "tr" ||
         tag == "track" || tag == "ul" || tag == "wbr" || tag == "xmp";
}

// True when two elements have the same set of parsed attributes (name + value,
// order-independent).  The namespace is always HTML in this parser, so it is
// not compared.
bool SameAttributes(const dom::Element& a, const dom::Element& b)
{
  const auto& aa = a.attributes();
  const auto& bb = b.attributes();
  if (aa.size() != bb.size()) {
    return false;
  }
  for (const dom::Attribute& attr : aa) {
    bool found = false;
    for (const dom::Attribute& other : bb) {
      if (other.name == attr.name) {
        if (other.value != attr.value) {
          return false;
        }
        found = true;
        break;
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

// Builds an element from a start tag token, copying its attributes.  The
// namespace defaults to HTML; foreign content passes the SVG or MathML
// namespace explicitly.
std::unique_ptr<dom::Element> CreateElement(const Token& token,
                                            std::string_view namespace_uri = kHtmlNamespace)
{
  // <template> becomes an HTMLTemplateElement so its children can be routed
  // into the template contents fragment (WHATWG HTML 13.2.5.3).  Only an HTML
  // <template> is a template element; an SVG/MathML element of the same name
  // is an ordinary foreign element.
  auto element = (namespace_uri == kHtmlNamespace && token.name == "template")
                     ? std::unique_ptr<dom::Element>(std::make_unique<dom::HTMLTemplateElement>())
                     : std::make_unique<dom::Element>(token.name, std::string(namespace_uri));
  for (const Attribute& attr : token.attributes) {
    // WHATWG 13.2.5.34 (attribute name state): "If there is already an
    // attribute on the token with the exact same name, then this is a
    // duplicate-attribute parse error and the new attribute must be removed
    // from the token."  The tokenizer keeps both, and SetAttribute
    // overwrites, so the *last* occurrence used to win.  Browsers keep the
    // first: `<div class="a" class="b">` is class="a".  This matters beyond
    // conformance -- it is a classic parser-differential surface for HTML
    // sanitizers and attribute allow-lists, which read the first occurrence
    // while a naive filter reads the last.
    if (element->GetAttribute(attr.name).has_value()) {
      continue;
    }
    element->SetAttribute(attr.name, attr.value);
  }
  return element;
}

// The start-tag set shared by the "in caption" and "in cell" insertion modes
// (13.2.6.4.11 / 13.2.6.4.15): elements that end the caption / cell.  Note
// that "table" is deliberately absent — a nested table is allowed inside a
// cell.
bool IsTableCaptionColumn(std::string_view tag)
{
  return tag == "caption" || tag == "col" || tag == "colgroup" || tag == "tbody" || tag == "td" ||
         tag == "tfoot" || tag == "th" || tag == "thead" || tag == "tr";
}

// Start tags the "in body" insertion mode ignores (WHATWG HTML 13.2.6.4.7):
// table structure elements and frame/head outside their proper context.  This
// matters for fragment parsing: div.innerHTML = "<td>x" must ignore the stray
// <td> rather than create a table cell.
bool IsIgnoredInBodyStartTag(std::string_view tag)
{
  return tag == "caption" || tag == "col" || tag == "colgroup" || tag == "frame" || tag == "head" ||
         tag == "tbody" || tag == "td" || tag == "tfoot" || tag == "th" || tag == "thead" ||
         tag == "tr";
}

} // namespace

// WHATWG HTML 13.2.5.3 ("appropriate place for inserting a node"): the step
// after foster parenting — "if the adjusted insertion location is inside a
// template element, let it instead be inside the template element's template
// contents, after its last child".  This keeps <template> children out of the
// element's own node tree, so template.content is populated as soon as the
// parser walks into the template.
std::pair<dom::Node*, dom::Node*> Parser::RerouteTemplateInsertion(dom::Node* parent,
                                                                   dom::Node* before)
{
  if (parent != nullptr && parent->node_type() == dom::NodeType::kElement) {
    if (dom::HTMLTemplateElement* tpl = static_cast<dom::Element*>(parent)->AsTemplate()) {
      return {tpl->content(), nullptr};
    }
  }
  return {parent, before};
}

dom::Node* Parser::FragmentInsertionTarget(dom::Node* parent) const
{
  // WHATWG HTML 13.4 step 9: set the insertion target redirection map's entry
  // for the root html element to the fragment.  Every insertion whose adjusted
  // insertion location is root therefore lands in the fragment instead.
  if (fragment_ != nullptr && parent == fragment_root_) {
    return fragment_.get();
  }
  return parent;
}

Parser::Parser(std::string_view html) : html_(html), tokenizer_(html) {}

Parser::Parser(std::string_view html, const dom::Element& context)
    : html_(html), tokenizer_(html), fragment_context_(&context)
{
  // WHATWG HTML 13.4: "set the state of the HTML parser's tokenization stage
  // as follows, switching on context".  StartRawText records the appropriate
  // end tag (the context element's tag name) so an embedded matching end tag
  // is tokenized, and selects RCDATA for title/textarea, script data for
  // script, and RAWTEXT for style/xmp/iframe/noembed/noframes/noscript (this
  // engine treats <noscript> as scripting-enabled, so RAWTEXT applies).
  const std::string_view tag = context.tag_name();
  if (tag == "title" || tag == "textarea" || tag == "script" || tag == "style" || tag == "xmp" ||
      tag == "iframe" || tag == "noembed" || tag == "noframes" || tag == "noscript") {
    tokenizer_.StartRawText(tag);
  } else if (tag == "plaintext") {
    tokenizer_.StartPlaintext();
  }
  // Any other element: leave the tokenizer in the data state.
}

std::unique_ptr<dom::Document> Parser::Parse()
{
  document_ = std::make_unique<dom::Document>();
  for (;;) {
    Token token = NextToken();
    if (token.type == TokenType::kEOF) {
      // Ensure the document skeleton (html/head/body) exists at EOF, mirroring
      // the WHATWG 'anything else' rules for each mode.
      while (mode_ != Mode::kInBody) {
        switch (mode_) {
        case Mode::kInitial:
          mode_ = Mode::kBeforeHtml;
          break;
        case Mode::kBeforeHtml:
          InsertElement(std::make_unique<dom::Element>("html"));
          mode_ = Mode::kBeforeHead;
          break;
        case Mode::kBeforeHead:
          InsertElement(std::make_unique<dom::Element>("head"));
          mode_ = Mode::kInHead;
          break;
        case Mode::kInHead:
          PopElement(); // implicit close of head
          mode_ = Mode::kAfterHead;
          break;
        case Mode::kAfterHead:
          InsertElement(std::make_unique<dom::Element>("body"));
          mode_ = Mode::kInBody;
          break;
        case Mode::kText:
          PopElement();
          mode_ = mode_before_text_;
          break;
        case Mode::kAfterBody:
        case Mode::kAfterAfterBody:
          mode_ = Mode::kInBody;
          break;
        case Mode::kInTable:
        case Mode::kInTableText:
        case Mode::kInCaption:
        case Mode::kInColumnGroup:
        case Mode::kInTableBody:
        case Mode::kInRow:
        case Mode::kInCell:
        case Mode::kInSelect:
        case Mode::kInSelectInTable:
          // EOF in a table/select insertion mode is processed with the "in
          // body" rules (13.2.6.4.9), which simply stop parsing here.
          mode_ = Mode::kInBody;
          break;
        case Mode::kInTemplate:
          // 13.2.6.4.18 EOF: with no template element on the stack, stop
          // parsing (the fragment case).  Otherwise pop through the template,
          // clear active formatting to the marker, pop its template insertion
          // mode, reset the insertion mode and reprocess the EOF token -- the
          // enclosing while loop performs that reprocessing.
          if (!StackHasTemplate()) {
            mode_ = Mode::kInBody; // stop parsing
          } else {
            PopThrough("template");
            ClearActiveFormattingToMarker();
            if (!template_modes_.empty()) {
              template_modes_.pop_back();
            }
            ResetInsertionMode();
          }
          break;
        case Mode::kInBody:
          break;
        }
      }
      break;
    }
    ProcessToken(std::move(token));
  }
  // The form element pointer only has meaning for the duration of one parse
  // (WHATWG 13.2.1).  A Parser is single-use, but clear it so no stale pointer
  // can survive if Parse() is ever called again.
  form_element_ = nullptr;
  return std::move(document_);
}

std::unique_ptr<dom::DocumentFragment> Parser::ParseFragment()
{
  // WHATWG HTML 13.4 "Parsing HTML fragments".  Steps 5-9:
  //   * Let root be a new html element; append it to the document.
  //   * Set the stack of open elements to contain just root.
  //   * Redirect insertions addressed at root into the fragment (modelled here
  //     by FragmentInsertionTarget rather than an explicit redirection map).
  document_ = std::make_unique<dom::Document>();
  fragment_ = std::make_unique<dom::DocumentFragment>();
  auto root = std::make_unique<dom::Element>("html");
  fragment_root_ = root.get();
  document_->AppendChild(std::move(root));
  stack_.clear();
  stack_.push_back(fragment_root_);

  // WHATWG 13.4 step 4: "If context is a template element, then push 'in
  // template' onto the stack of template insertion modes."  ResetInsertionMode
  // then selects that mode for the fragment.  (The parsed nodes still land in
  // the returned DocumentFragment: the context element is never inserted, so
  // its own template contents fragment is not the parse target.  This matches
  // the innerHTML-on-a-<template> caller, which moves the result itself.)
  if (fragment_context_ != nullptr && fragment_context_->tag_name() == "template") {
    template_modes_.push_back(Mode::kInTemplate);
  }

  // Step 11: "Reset the parser's insertion mode appropriately."  In the
  // fragment case this reads the fragment context element (13.2.6.1).
  ResetInsertionMode();

  for (;;) {
    Token token = NextToken();
    if (token.type == TokenType::kEOF) {
      // "In table text" buffers character tokens until a non-character token;
      // let the EOF token flush the buffer before stopping.
      if (mode_ == Mode::kInTableText && !pending_table_chars_.empty()) {
        ProcessToken(std::move(token));
        continue;
      }
      break;
    }
    ProcessToken(std::move(token));
  }
  form_element_ = nullptr; // no meaning outside the parse; see Parse()
  return std::move(fragment_);
}

Token Parser::NextToken()
{
  if (pending_.has_value()) {
    Token token = std::move(pending_.value());
    pending_.reset();
    return token;
  }
  // The tokenizer must know whether a "<![CDATA[" starts a CDATA section or a
  // bogus comment, which depends on the adjusted current node (WHATWG
  // 13.2.5.42).  The tree constructor updates it before every pull.
  tokenizer_.SetForeignContext(IsAdjustedCurrentNodeForeign());
  return tokenizer_.Next();
}

// WHATWG 13.2.4.2 / 13.2.6.1: the adjusted current node is the fragment
// context element when fragment parsing and the stack of open elements has
// only one element in it; otherwise it is the current node.
dom::Element* Parser::AdjustedCurrentNode() const
{
  if (fragment_context_ != nullptr && stack_.size() == 1) {
    return const_cast<dom::Element*>(fragment_context_);
  }
  return stack_.empty() ? nullptr : stack_.back();
}

bool Parser::IsAdjustedCurrentNodeForeign() const
{
  const dom::Element* node = AdjustedCurrentNode();
  return node != nullptr && node->namespace_uri() != kHtmlNamespace;
}

// The tree construction dispatcher (WHATWG 13.2.6): returns true when the
// token must be handled by the foreign content rules rather than the current
// insertion mode.  Tokens inside a MathML text integration point or an HTML
// integration point are handled by the HTML rules instead.
bool Parser::ShouldProcessInForeignContent(const Token& token) const
{
  const dom::Element* node = AdjustedCurrentNode();
  if (node == nullptr || node->namespace_uri() == kHtmlNamespace) {
    return false;
  }
  if (token.type == TokenType::kEOF) {
    return false;
  }
  if (IsMathMlTextIntegrationPoint(*node)) {
    if (token.type == TokenType::kStartTag && token.name != "mglyph" &&
        token.name != "malignmark") {
      return false;
    }
    if (token.type == TokenType::kCharacter) {
      return false;
    }
  }
  if (node->namespace_uri() == kMathMlNamespace && node->tag_name() == "annotation-xml" &&
      token.type == TokenType::kStartTag && token.name == "svg") {
    return false;
  }
  if (IsHtmlIntegrationPoint(*node) &&
      (token.type == TokenType::kStartTag || token.type == TokenType::kCharacter)) {
    return false;
  }
  return true;
}

// The rules for parsing tokens in foreign content (WHATWG 13.2.6.5).
void Parser::ProcessForeignContent(Token token)
{
  switch (token.type) {
  case TokenType::kCharacter:
    // U+0000 NULL is replaced with U+FFFD by AppendTextAt; whitespace and any
    // other character are inserted (no active formatting reconstruction in
    // foreign content).
    AppendText(std::move(token.data));
    return;

  case TokenType::kComment:
    AppendNode(std::make_unique<dom::Comment>(token.data));
    return;

  case TokenType::kDoctype:
    return; // parse error; ignored

  case TokenType::kStartTag: {
    // A breakout start tag (or </p>/</br>, handled in the end tag case) pops
    // foreign elements back to an HTML element or integration point and the
    // token is reprocessed with the HTML rules.
    if (IsForeignContentBreakoutStartTag(token)) {
      while (CurrentNode() != nullptr && CurrentNode()->namespace_uri() != kHtmlNamespace &&
             !IsMathMlTextIntegrationPoint(*CurrentNode()) &&
             !IsHtmlIntegrationPoint(*CurrentNode())) {
        // Stop at the topmost element (the synthetic/fragment root): never pop
        // the root off the stack (fragment case).
        if (stack_.size() <= 1) {
          break;
        }
        PopElement();
      }
      Reprocess(std::move(token));
      return;
    }

    const dom::Element* adjusted = AdjustedCurrentNode();
    // The namespace of the adjusted current node is where the element is
    // created.  Adjust the token's tag/attribute names first ("adjust SVG
    // tag names", "adjust SVG attributes", "adjust MathML attributes").
    std::string_view name = token.name;
    if (adjusted != nullptr && adjusted->namespace_uri() == kSvgNamespace) {
      name = AdjustSvgTagName(token.name);
      if (name != token.name) {
        token.name = std::string(name);
      }
      AdjustSvgAttributes(token);
    } else if (adjusted != nullptr && adjusted->namespace_uri() == kMathMlNamespace) {
      AdjustMathMlAttributes(token);
    }
    // "Adjust foreign attributes" (xlink:/xml:/xmlns:) is NOT IMPLEMENTED:
    // dom::Attribute stores only a name and a value, so a namespaced attribute
    // (prefix + local name + XML/XLink/XMLNS namespace) cannot be represented.
    // See docs/html/README.md.
    const std::string_view ns =
        adjusted != nullptr ? adjusted->namespace_uri() : std::string_view(kHtmlNamespace);
    InsertElement(CreateElement(token, ns));
    if (token.self_closing) {
      // For an SVG <script> the spec acknowledges the flag and runs the
      // script end tag steps; script execution is NOT IMPLEMENTED in this
      // engine, so it is treated as the ordinary pop below.
      PopElement();
    }
    return;
  }

  case TokenType::kEndTag: {
    // An end tag whose name is "br" or "p" breaks out of foreign content
    // exactly like the breakout start tags above.
    if (token.name == "br" || token.name == "p") {
      while (CurrentNode() != nullptr && CurrentNode()->namespace_uri() != kHtmlNamespace &&
             !IsMathMlTextIntegrationPoint(*CurrentNode()) &&
             !IsHtmlIntegrationPoint(*CurrentNode())) {
        if (stack_.size() <= 1) {
          break;
        }
        PopElement();
      }
      Reprocess(std::move(token));
      return;
    }
    // An SVG </script> pops the current node.  (The SVG script execution steps
    // are NOT IMPLEMENTED.)
    if (token.name == "script" && CurrentNode() != nullptr &&
        CurrentNode()->namespace_uri() == kSvgNamespace) {
      PopElement();
      return;
    }

    // Any other end tag: walk down the stack looking for a matching node.
    if (stack_.empty()) {
      return;
    }
    std::size_t index = stack_.size() - 1;
    dom::Element* node = stack_[index];
    // (A non-matching current node is a parse error, but the walk continues.)
    for (;;) {
      if (index == 0) {
        return; // topmost element; fragment case
      }
      if (base::ToLower(node->tag_name()) == token.name) {
        while (!stack_.empty()) {
          dom::Element* popped = stack_.back();
          PopElement();
          if (popped == node) {
            break;
          }
        }
        return;
      }
      --index;
      node = stack_[index];
      if (node->namespace_uri() == kHtmlNamespace) {
        // Process the token with the HTML rules for the current insertion
        // mode.  Bypass the dispatcher: the adjusted current node may still be
        // foreign, but the spec requires the HTML rules here.
        ProcessEndTag(std::move(token));
        return;
      }
    }
  }

  case TokenType::kEOF:
    return; // never reached (EOF is always handled by the HTML rules)
  }
}

void Parser::Reprocess(Token token)
{
  pending_ = std::move(token);
}

dom::Element* Parser::CurrentNode()
{
  return stack_.empty() ? nullptr : stack_.back();
}

void Parser::AppendNode(std::unique_ptr<dom::Node> node)
{
  auto [parent, before] = AdjustedInsertionLocation();
  parent = FragmentInsertionTarget(parent);
  std::tie(parent, before) = RerouteTemplateInsertion(parent, before);
  InsertNodeAt(parent, before, std::move(node));
}

dom::Element* Parser::InsertElement(std::unique_ptr<dom::Element> element)
{
  // Depth guard: drop over-deep subtrees instead of building a DOM so deep
  // that the recursive style/layout walks overflow the stack.  The dropped
  // element is simply destroyed with |element|.
  if (stack_.size() >= kMaxDepth) {
    skip_depth_ = 1;
    return nullptr;
  }
  dom::Element* raw = element.get();
  auto [parent, before] = AdjustedInsertionLocation();
  parent = FragmentInsertionTarget(parent);
  std::tie(parent, before) = RerouteTemplateInsertion(parent, before);
  InsertNodeAt(parent, before, std::move(element));
  stack_.push_back(raw);
  return raw;
}

void Parser::PopElement()
{
  if (skip_depth_ > 0) {
    --skip_depth_; // keep the real stack balanced while discarding
    return;
  }
  stack_.pop_back();
}

void Parser::PopThrough(std::string_view tag)
{
  while (!stack_.empty()) {
    dom::Element* element = stack_.back();
    PopElement();
    if (element->tag_name() == tag) {
      break;
    }
  }
}

void Parser::AppendText(std::string&& text)
{
  auto [parent, before] = AdjustedInsertionLocation();
  parent = FragmentInsertionTarget(parent);
  std::tie(parent, before) = RerouteTemplateInsertion(parent, before);
  AppendTextAt(parent, before, std::move(text));
}

// Whether |tag| terminates scope searches.  These are the WHATWG 13.2.6 scope
// boundaries for the default scope (applet, caption, html, table, td, th,
// marquee, object, template) plus the MathML/SVG ones we do not create.  The
// HTML parser never produces SVG/MathML elements, so those boundaries are
// omitted.
bool IsScopeBoundaryTag(std::string_view tag)
{
  return tag == "applet" || tag == "caption" || tag == "html" || tag == "table" || tag == "td" ||
         tag == "th" || tag == "marquee" || tag == "object" || tag == "template";
}

bool Parser::InScope(std::string_view tag) const
{
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    const std::string_view current = (*it)->tag_name();
    if (current == tag) {
      return true;
    }
    if (IsScopeBoundaryTag(current)) {
      return false;
    }
  }
  return false;
}

// Button scope (WHATWG 13.2.6): the default scope boundaries plus `button`.
// The "close a p element" step runs in button scope, so an open <p> nested
// inside a <button> must NOT be closed by a following break-out start tag
// (e.g. <div>), whereas a <p> inside an <ol>/<ul>/<li> still is.
bool Parser::InButtonScope(std::string_view tag) const
{
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    const std::string_view current = (*it)->tag_name();
    if (current == tag) {
      return true;
    }
    if (IsScopeBoundaryTag(current) || current == "button") {
      return false;
    }
  }
  return false;
}

dom::Element* Parser::FindInStack(std::string_view tag) const
{
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    if ((*it)->tag_name() == tag) {
      return *it;
    }
  }
  return nullptr;
}

dom::Element* Parser::FindInScopeElement(std::string_view tag) const
{
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    if ((*it)->tag_name() == tag) {
      return *it;
    }
    if (IsScopeBoundaryTag((*it)->tag_name())) {
      return nullptr;
    }
  }
  return nullptr;
}

void Parser::ClosePElement()
{
  // "close a p element": only if the open <p> is in button scope.
  if (InButtonScope("p")) {
    PopThrough("p");
  }
}

bool Parser::IsVoidElement(std::string_view tag) const
{
  return tag == "area" || tag == "base" || tag == "basefont" || tag == "bgsound" || tag == "br" ||
         tag == "col" || tag == "embed" || tag == "hr" || tag == "img" || tag == "input" ||
         tag == "keygen" || tag == "link" || tag == "meta" || tag == "param" || tag == "source" ||
         tag == "track" || tag == "wbr";
}

bool Parser::IsBlockElement(std::string_view tag) const
{
  return tag == "address" || tag == "article" || tag == "aside" || tag == "blockquote" ||
         tag == "body" || tag == "caption" || tag == "dd" || tag == "details" || tag == "dialog" ||
         tag == "div" || tag == "dl" || tag == "dt" || tag == "fieldset" || tag == "figcaption" ||
         tag == "figure" || tag == "footer" || tag == "form" || tag == "h1" || tag == "h2" ||
         tag == "h3" || tag == "h4" || tag == "h5" || tag == "h6" || tag == "header" ||
         tag == "hgroup" || tag == "hr" || tag == "li" || tag == "main" || tag == "menu" ||
         tag == "nav" || tag == "ol" || tag == "p" || tag == "pre" || tag == "section" ||
         tag == "summary" || tag == "table" || tag == "tbody" || tag == "td" || tag == "tfoot" ||
         tag == "th" || tag == "thead" || tag == "tr" || tag == "ul";
}

// "Table scope" boundaries (13.2.6.1): html, table, template.
bool Parser::InTableScope(std::string_view tag) const
{
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    const std::string_view current = (*it)->tag_name();
    if (current == tag) {
      return true;
    }
    if (current == "html" || current == "table" || current == "template") {
      return false;
    }
  }
  return false;
}

// "List item scope" boundaries (13.2.6.1): ol and ul, in addition to the
// default scope boundaries.
bool Parser::InListItemScope(std::string_view tag) const
{
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    const std::string_view current = (*it)->tag_name();
    if (current == tag) {
      return true;
    }
    if (current == "ol" || current == "ul") {
      return false;
    }
    if (IsScopeBoundaryTag(current)) {
      return false;
    }
  }
  return false;
}

// "Generate implied end tags" (13.2.6.3): pop dd, dt, li, optgroup, option,
// p, rb, rp, rt, rtc while the current node is one of those.  The optional
// |except| element is left in place.
void Parser::GenerateImpliedEndTags(std::optional<std::string_view> except)
{
  while (!stack_.empty()) {
    const std::string_view tag = stack_.back()->tag_name();
    const bool implied = tag == "dd" || tag == "dt" || tag == "li" || tag == "optgroup" ||
                         tag == "option" || tag == "p" || tag == "rb" || tag == "rp" ||
                         tag == "rt" || tag == "rtc";
    if (!implied) {
      break;
    }
    if (except.has_value() && tag == except.value()) {
      break;
    }
    PopElement();
  }
}

// "Generate all implied end tags thoroughly" (13.2.6.3): the larger set used
// by the </template> end tag rule (13.2.6.4.4), which also closes table
// structure elements that a template may have left open.
void Parser::GenerateImpliedEndTagsThoroughly()
{
  while (!stack_.empty()) {
    const std::string_view tag = stack_.back()->tag_name();
    const bool implied = tag == "caption" || tag == "colgroup" || tag == "dd" || tag == "dt" ||
                         tag == "li" || tag == "optgroup" || tag == "option" || tag == "p" ||
                         tag == "rb" || tag == "rp" || tag == "rt" || tag == "rtc" ||
                         tag == "tbody" || tag == "td" || tag == "tfoot" || tag == "th" ||
                         tag == "thead" || tag == "tr";
    if (!implied) {
      break;
    }
    PopElement();
  }
}

// "Clear the stack back to a table context" (13.2.6.4.9).
void Parser::ClearStackBackToTableContext()
{
  while (!stack_.empty()) {
    const std::string_view tag = stack_.back()->tag_name();
    if (tag == "table" || tag == "template" || tag == "html") {
      break;
    }
    PopElement();
  }
}

// "Clear the stack back to a table body context" (13.2.6.4.13).
void Parser::ClearStackBackToTableBodyContext()
{
  while (!stack_.empty()) {
    const std::string_view tag = stack_.back()->tag_name();
    if (tag == "tbody" || tag == "tfoot" || tag == "thead" || tag == "template" || tag == "html") {
      break;
    }
    PopElement();
  }
}

// "Clear the stack back to a table row context" (13.2.6.4.14).
void Parser::ClearStackBackToTableRowContext()
{
  while (!stack_.empty()) {
    const std::string_view tag = stack_.back()->tag_name();
    if (tag == "tr" || tag == "template" || tag == "html") {
      break;
    }
    PopElement();
  }
}

// "Close the cell" (13.2.6.4.15).
void Parser::CloseTableCell()
{
  GenerateImpliedEndTags();
  while (!stack_.empty()) {
    const std::string_view tag = stack_.back()->tag_name();
    PopElement();
    if (tag == "td" || tag == "th") {
      break;
    }
  }
  ClearActiveFormattingToMarker();
  mode_ = Mode::kInRow;
}

// "Reset the insertion mode appropriately" (13.2.6.1).  Tables restore the
// insertion mode by walking the stack of open elements.
void Parser::ResetInsertionMode()
{
  bool last = false;
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    dom::Element* node = *it;
    const bool is_first = (it + 1 == stack_.rend());
    if (is_first) {
      last = true;
    }
    // Fragment case (13.2.6.1): the parser's fragment context element stands
    // in for the synthetic root html element, so a fragment reports the
    // context's insertion mode (e.g. a <table> context is "in table", a plain
    // <div> context falls through to "in body").  The context element is never
    // pushed onto the stack, so substituting it here is what makes the
    // "last is false" guards (td/th/select/head) behave as the spec requires.
    const std::string_view tag = (is_first && fragment_context_ != nullptr)
                                     ? fragment_context_->tag_name()
                                     : node->tag_name();
    if (tag == "select" && !last) {
      // "If node is a select element": the surrounding table context decides
      // between the two select modes (13.2.6.4.17).
      const bool table_context = mode_ == Mode::kInTable || mode_ == Mode::kInCaption ||
                                 mode_ == Mode::kInTableBody || mode_ == Mode::kInRow ||
                                 mode_ == Mode::kInCell;
      mode_ = table_context ? Mode::kInSelectInTable : Mode::kInSelect;
      return;
    }
    if ((tag == "td" || tag == "th") && !last) {
      mode_ = Mode::kInCell;
      return;
    }
    if (tag == "tr") {
      mode_ = Mode::kInRow;
      return;
    }
    if (tag == "tbody" || tag == "thead" || tag == "tfoot") {
      mode_ = Mode::kInTableBody;
      return;
    }
    if (tag == "caption") {
      mode_ = Mode::kInCaption;
      return;
    }
    if (tag == "colgroup") {
      mode_ = Mode::kInColumnGroup;
      return;
    }
    if (tag == "table") {
      mode_ = Mode::kInTable;
      return;
    }
    if (tag == "template") {
      // WHATWG 13.2.6.1: "If node is a template element, then switch the
      // insertion mode to the current template insertion mode and return."
      // The stack is non-empty whenever a template element is open; the
      // fallback keeps the parser well-defined for degenerate fragment input.
      mode_ = template_modes_.empty() ? Mode::kInBody : template_modes_.back();
      return;
    }
    if (tag == "head" && !last) {
      // "If node is a head element and last is false, then switch the
      // insertion mode to in head and return."  This matters when </template>
      // rewinds to a <head> that is still on the stack.
      mode_ = Mode::kInHead;
      return;
    }
    if (tag == "body") {
      mode_ = Mode::kInBody;
      return;
    }
    if (tag == "html") {
      mode_ = head_element_ != nullptr ? Mode::kAfterHead : Mode::kBeforeHead;
      return;
    }
    if (last) {
      mode_ = Mode::kInBody;
      return;
    }
  }
}

void Parser::PushFormattingMarker()
{
  active_formatting_.push_back(nullptr);
}

// "Clear the list of active formatting elements up to the last marker"
// (13.2.6.4.9).
void Parser::ClearActiveFormattingToMarker()
{
  while (!active_formatting_.empty()) {
    dom::Element* entry = active_formatting_.back();
    active_formatting_.pop_back();
    if (entry == nullptr) {
      break;
    }
  }
}

bool Parser::StackHasTemplate() const
{
  return FindInStack("template") != nullptr;
}

// "<template> start tag" (WHATWG 13.2.6.4.4, the in head rules used by in
// body, in table and in template): insert the element, push a marker onto the
// list of active formatting elements, set the insertion mode to "in template"
// and push it onto the stack of template insertion modes.
//
// The standard's "set the frameset-ok flag to not ok" step is NOT MODELLED:
// this parser has no frameset-ok flag and never implements the "in frameset"
// insertion mode, so no observable behaviour depends on it.
void Parser::OpenTemplate(Token token)
{
  InsertElement(CreateElement(token));
  PushFormattingMarker();
  mode_ = Mode::kInTemplate;
  template_modes_.push_back(Mode::kInTemplate);
}

// "</template> end tag" (WHATWG 13.2.6.4.4).  Implemented here because the in
// body, in table, in table body, in row, in column group, in select and in
// template rules all delegate to the in head rules for it.
void Parser::CloseTemplate()
{
  if (!StackHasTemplate()) {
    return; // parse error; ignore
  }
  GenerateImpliedEndTagsThoroughly();
  // "If the current node is not a template element, then this is a parse
  // error" -- no action beyond the diagnostic.
  PopThrough("template");
  ClearActiveFormattingToMarker();
  if (!template_modes_.empty()) {
    template_modes_.pop_back();
  }
  ResetInsertionMode();
}

// The adjusted insertion location (13.2.6.1).  When foster parenting is
// enabled and the current node is a table, tbody, tfoot, thead or tr, content
// is inserted before the table instead of inside it.
std::pair<dom::Node*, dom::Node*> Parser::AdjustedInsertionLocation() const
{
  dom::Node* target = stack_.empty() ? nullptr : stack_.back();
  if (target == nullptr) {
    target = document_.get();
  }
  const std::string_view target_tag = target->node_type() == dom::NodeType::kElement
                                          ? static_cast<dom::Element*>(target)->tag_name()
                                          : std::string_view();
  if (foster_parenting_ && (target_tag == "table" || target_tag == "tbody" ||
                            target_tag == "tfoot" || target_tag == "thead" || target_tag == "tr")) {
    // Find the last table element in the stack of open elements.
    dom::Element* last_table = nullptr;
    for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
      if ((*it)->tag_name() == "table") {
        last_table = *it;
        break;
      }
    }
    if (last_table == nullptr) {
      // Fragment case: insert into the html element.
      return stack_.empty() ? std::make_pair(static_cast<dom::Node*>(document_.get()),
                                             static_cast<dom::Node*>(nullptr))
                            : std::make_pair(static_cast<dom::Node*>(stack_.front()),
                                             static_cast<dom::Node*>(nullptr));
    }
    if (last_table->parent() != nullptr) {
      // Insert immediately before the table in its parent.
      return std::make_pair(last_table->parent(), static_cast<dom::Node*>(last_table));
    }
    // The table is the root; insert into the element above it in the stack.
    for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
      if (*it == last_table) {
        if (it + 1 != stack_.rend()) {
          return std::make_pair(static_cast<dom::Node*>(*(it + 1)),
                                static_cast<dom::Node*>(nullptr));
        }
        break;
      }
    }
    return std::make_pair(static_cast<dom::Node*>(document_.get()),
                          static_cast<dom::Node*>(nullptr));
  }
  return std::make_pair(target, static_cast<dom::Node*>(nullptr));
}

void Parser::InsertNodeAt(dom::Node* parent, dom::Node* before, std::unique_ptr<dom::Node> node)
{
  if (parent == nullptr) {
    parent = document_.get();
  }
  if (before != nullptr) {
    parent->InsertBefore(std::move(node), before);
  } else {
    parent->AppendChild(std::move(node));
  }
}

// Inserts text at an adjusted insertion location, merging with an adjacent
// text node when possible.
void Parser::AppendTextAt(dom::Node* parent, dom::Node* before, std::string&& text)
{
  // Transfer the tokenizer's buffer directly to new text nodes unless
  // U+0000 needs replacing. Copy spans between NULs in the uncommon case.
  if (auto nul = text.find('\0'); nul != std::string::npos) {
    std::string clean;
    clean.reserve(text.size());
    std::size_t start = 0;
    do {
      clean.append(text, start, nul - start);
      clean += "\xEF\xBF\xBD"; // U+FFFD
      start = nul + 1;
      nul = text.find('\0', start);
    } while (nul != std::string::npos);
    clean.append(text, start);
    text = std::move(clean);
  }
  if (before != nullptr) {
    // Merge with the previous sibling if it is a text node.
    dom::Node* prev = nullptr;
    for (dom::Node* child : parent->ChildNodes()) {
      if (child == before) {
        break;
      }
      prev = child;
    }
    if (prev != nullptr && prev->node_type() == dom::NodeType::kText) {
      static_cast<dom::Text*>(prev)->AppendData(text);
      return;
    }
    parent->InsertBefore(std::make_unique<dom::Text>(std::move(text)), before);
    return;
  }
  dom::Node* last = parent->last_child();
  if (last != nullptr && last->node_type() == dom::NodeType::kText) {
    static_cast<dom::Text*>(last)->AppendData(text);
    return;
  }
  parent->AppendChild(std::make_unique<dom::Text>(std::move(text)));
}

dom::Element* Parser::CloneElement(const dom::Element& source)
{
  auto element = std::make_unique<dom::Element>(std::string(source.tag_name()));
  for (const dom::Attribute& attr : source.attributes()) {
    element->SetAttribute(attr.name, attr.value);
  }
  return element.release();
}

bool Parser::IsRawTextElement(std::string_view tag) const
{
  return tag == "xmp" || tag == "iframe" || tag == "noembed";
}

void Parser::PushActiveFormatting(dom::Element* element)
{
  // Noah's Ark clause: at most three elements with the same tag name,
  // namespace, and attributes after the last marker.
  int same = 0;
  dom::Element* earliest = nullptr;
  for (dom::Element* existing : active_formatting_) {
    if (existing == nullptr) {
      continue;
    }
    if (existing->tag_name() == element->tag_name() && SameAttributes(*existing, *element)) {
      ++same;
      if (earliest == nullptr) {
        earliest = existing;
      }
    }
  }
  if (same >= 3 && earliest != nullptr) {
    RemoveFromActiveFormatting(earliest);
  }
  active_formatting_.push_back(element);
}

void Parser::RemoveFromActiveFormatting(dom::Element* element)
{
  active_formatting_.erase(
      std::remove(active_formatting_.begin(), active_formatting_.end(), element),
      active_formatting_.end());
}

bool Parser::InActiveFormatting(dom::Element* element) const
{
  return std::find(active_formatting_.begin(), active_formatting_.end(), element) !=
         active_formatting_.end();
}

bool Parser::InStack(dom::Element* element) const
{
  return std::find(stack_.begin(), stack_.end(), element) != stack_.end();
}

bool Parser::ElementInScope(dom::Element* element) const
{
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    if (*it == element) {
      return true;
    }
    if (IsScopeBoundaryTag((*it)->tag_name())) {
      return false;
    }
  }
  return false;
}

void Parser::ReconstructActiveFormatting()
{
  if (active_formatting_.empty()) {
    return;
  }
  dom::Element* last = active_formatting_.back();
  if (last == nullptr || InStack(last)) {
    return;
  }
  // Rewind to the earliest entry (from the end) that is not a marker and not
  // in the stack; that is the first element that needs reconstructing.
  std::size_t entry = active_formatting_.size() - 1;
  while (entry > 0) {
    dom::Element* candidate = active_formatting_[entry - 1];
    if (candidate == nullptr || InStack(candidate)) {
      break;
    }
    --entry;
  }
  // Create a fresh element for every entry from `entry` to the end.
  for (std::size_t i = entry; i < active_formatting_.size(); ++i) {
    dom::Element* old = active_formatting_[i];
    if (old == nullptr) {
      continue;
    }
    dom::Element* fresh = CloneElement(*old);
    InsertElement(std::unique_ptr<dom::Element>(fresh));
    active_formatting_[i] = fresh;
  }
}

void Parser::RunAdoptionAgency(std::string_view subject)
{
  dom::Element* current = CurrentNode();
  if (current != nullptr && current->tag_name() == subject && !InActiveFormatting(current)) {
    PopElement();
    return;
  }

  auto stack_index = [&](dom::Element* e) {
    for (std::size_t i = 0; i < stack_.size(); ++i) {
      if (stack_[i] == e) {
        return static_cast<long>(i);
      }
    }
    return -1L;
  };
  auto active_index = [&](dom::Element* e) {
    for (std::size_t i = 0; i < active_formatting_.size(); ++i) {
      if (active_formatting_[i] == e) {
        return static_cast<long>(i);
      }
    }
    return -1L;
  };
  auto move_node = [&](dom::Node* new_parent, dom::Node* n) {
    if (n->parent() == new_parent) {
      return;
    }
    if (n->parent() != nullptr) {
      std::unique_ptr<dom::Node> detached = n->parent()->RemoveChild(n);
      new_parent->AppendChild(std::move(detached));
    } else {
      new_parent->AppendChild(std::unique_ptr<dom::Node>(n));
    }
  };

  // The adoption agency algorithm.  Every path in the body either completes
  // the reconstruction or returns, so it runs a single pass.
  {
    // Find the formatting element: the last element in the list (no markers)
    // whose tag name is `subject`.
    dom::Element* formatting = nullptr;
    for (auto it = active_formatting_.rbegin(); it != active_formatting_.rend(); ++it) {
      if (*it != nullptr && (*it)->tag_name() == subject) {
        formatting = *it;
        break;
      }
    }
    if (formatting == nullptr) {
      if (InScope(subject)) {
        PopThrough(subject);
      }
      return;
    }
    if (!InStack(formatting)) {
      RemoveFromActiveFormatting(formatting);
      return;
    }
    if (!ElementInScope(formatting)) {
      return;
    }

    const long fmt_idx = stack_index(formatting);

    // Furthest block: the first special element below formatting (toward the
    // current node).
    dom::Element* furthest_block = nullptr;
    for (long i = fmt_idx + 1; i < static_cast<long>(stack_.size()); ++i) {
      if (IsSpecialElement(stack_[static_cast<std::size_t>(i)]->tag_name())) {
        furthest_block = stack_[static_cast<std::size_t>(i)];
        break;
      }
    }

    if (furthest_block == nullptr) {
      // Pop nodes from the current node up to and including formatting.
      while (!stack_.empty()) {
        dom::Element* e = stack_.back();
        PopElement();
        if (e == formatting) {
          break;
        }
      }
      RemoveFromActiveFormatting(formatting);
      return;
    }

    dom::Element* common_ancestor =
        (fmt_idx - 1 >= 0) ? stack_[static_cast<std::size_t>(fmt_idx - 1)] : nullptr;
    long bookmark = active_index(formatting);

    // Inner loop (WHATWG 13.2.6.4.7): walk down the stack from the element
    // just below furthest_block toward the formatting element.  |node_pos| is
    // the stack index of the element *below* the one currently being examined,
    // so it stays valid even after the examined node is removed from the stack
    // (removal shifts only elements above it, never below it).  This avoids
    // re-indexing a removed node (which would return -1 and overflow).
    dom::Element* node = furthest_block;
    dom::Element* last_node = furthest_block;
    long node_pos = stack_index(furthest_block);

    int inner = 0;
    for (;;) {
      ++inner;
      if (node_pos <= 0) {
        // Nothing below furthest_block in the stack: nothing left to re-parent.
        node = nullptr;
        break;
      }
      node = stack_[static_cast<std::size_t>(node_pos - 1)];
      --node_pos;
      if (node == formatting) {
        break;
      }
      if (inner > 3 && InActiveFormatting(node)) {
        RemoveFromActiveFormatting(node);
      }
      if (!InActiveFormatting(node)) {
        auto it = std::find(stack_.begin(), stack_.end(), node);
        if (it != stack_.end()) {
          stack_.erase(it);
        }
        continue;
      }
      dom::Element* fresh = CloneElement(*node);
      *std::find(active_formatting_.begin(), active_formatting_.end(), node) = fresh;
      *std::find(stack_.begin(), stack_.end(), node) = fresh;
      node = fresh;
      if (last_node == furthest_block) {
        bookmark = active_index(node) + 1;
      }
      move_node(node, last_node);
      last_node = node;
    }

    if (common_ancestor != nullptr) {
      move_node(common_ancestor, last_node);
    }

    dom::Element* new_formatting = CloneElement(*formatting);
    while (furthest_block->first_child() != nullptr) {
      dom::Node* child = furthest_block->first_child();
      std::unique_ptr<dom::Node> detached = furthest_block->RemoveChild(child);
      new_formatting->AppendChild(std::move(detached));
    }
    furthest_block->AppendChild(std::unique_ptr<dom::Node>(new_formatting));

    {
      auto it = std::find(active_formatting_.begin(), active_formatting_.end(), formatting);
      if (it != active_formatting_.end()) {
        active_formatting_.erase(it);
      }
      std::size_t pos = static_cast<std::size_t>(std::max(0L, bookmark));
      if (pos > active_formatting_.size()) {
        pos = active_formatting_.size();
      }
      active_formatting_.insert(active_formatting_.begin() + static_cast<long>(pos),
                                new_formatting);
    }

    {
      auto it = std::find(stack_.begin(), stack_.end(), formatting);
      if (it != stack_.end()) {
        stack_.erase(it);
      }
      auto fb = std::find(stack_.begin(), stack_.end(), furthest_block);
      if (fb != stack_.end()) {
        stack_.insert(fb, new_formatting); // immediately below furthest block
      } else {
        stack_.push_back(new_formatting);
      }
    }

    return;
  }
}

void Parser::ProcessToken(Token token)
{
  // While an over-deep subtree is being discarded, only track the nesting
  // balance; no DOM nodes are created (see InsertElement).
  if (skip_depth_ > 0) {
    switch (token.type) {
    case TokenType::kStartTag:
      ++skip_depth_;
      return;
    case TokenType::kEndTag:
      --skip_depth_;
      return;
    default:
      return; // characters, comments, doctype, EOF: all dropped
    }
  }
  // The "in table text" insertion mode buffers character tokens; any other
  // token flushes the pending characters first (13.2.6.4.10).
  if (mode_ == Mode::kInTableText && token.type != TokenType::kCharacter) {
    bool has_non_whitespace = false;
    for (const Token& pending : pending_table_chars_) {
      if (!IsAllWhitespace(pending.data)) {
        has_non_whitespace = true;
        break;
      }
    }
    if (has_non_whitespace) {
      // Foster-parent the pending characters via the in-table "anything else"
      // entry (in body rules with foster parenting enabled).
      foster_parenting_ = true;
      mode_ = Mode::kInBody;
      for (Token& pending : pending_table_chars_) {
        ProcessCharacter(std::move(pending));
      }
      foster_parenting_ = false;
    } else {
      // All whitespace: insert into the current (table-ish) node.
      for (Token& pending : pending_table_chars_) {
        AppendText(std::move(pending.data));
      }
    }
    pending_table_chars_.clear();
    mode_ = original_mode_;
    Reprocess(std::move(token));
    return;
  }
  // Tree construction dispatcher (WHATWG 13.2.6): a token whose adjusted
  // current node is in a foreign namespace (and is not an integration point
  // exception) is processed by the foreign content rules, independently of
  // the current insertion mode.
  if (ShouldProcessInForeignContent(token)) {
    ProcessForeignContent(std::move(token));
    return;
  }
  switch (token.type) {
  case TokenType::kDoctype:
    // A DOCTYPE token is only processed in the "initial" insertion mode;
    // anywhere else it is a parse error and is ignored (13.2.6.4).  In
    // "initial" it inserts a DocumentType node (13.2.6.4.1), which
    // document.doctype exposes.
    if (mode_ == Mode::kInitial) {
      AppendNode(std::make_unique<dom::DocumentType>(token.name, token.public_id, token.system_id));
      mode_ = Mode::kBeforeHtml;
    }
    return;
  case TokenType::kComment:
    ProcessComment(std::move(token));
    return;
  case TokenType::kCharacter:
    ProcessCharacter(std::move(token));
    return;
  case TokenType::kStartTag:
    ProcessStartTag(std::move(token));
    return;
  case TokenType::kEndTag:
    ProcessEndTag(std::move(token));
    return;
  case TokenType::kEOF:
    return;
  }
}

void Parser::ProcessComment(Token token)
{
  switch (mode_) {
  case Mode::kAfterBody:
  case Mode::kAfterAfterBody: {
    dom::Element* html = FindInStack("html");
    if (html != nullptr) {
      html->AppendChild(std::make_unique<dom::Comment>(token.data));
    }
    return;
  }
  case Mode::kInitial:
  case Mode::kBeforeHtml:
  case Mode::kBeforeHead:
  case Mode::kInHead:
  case Mode::kAfterHead:
  case Mode::kInBody:
  case Mode::kText:
  case Mode::kInTable:
  case Mode::kInTableText:
  case Mode::kInCaption:
  case Mode::kInColumnGroup:
  case Mode::kInTableBody:
  case Mode::kInRow:
  case Mode::kInCell:
  case Mode::kInSelect:
  case Mode::kInSelectInTable:
  case Mode::kInTemplate: // 13.2.6.4.18: comments use the in body rules
    AppendNode(std::make_unique<dom::Comment>(token.data));
    return;
  }
}

void Parser::ProcessCharacter(Token token)
{
  switch (mode_) {
  case Mode::kInitial:
    if (IsAllWhitespace(token.data)) {
      return;
    }
    mode_ = Mode::kBeforeHtml;
    Reprocess(std::move(token));
    return;

  case Mode::kBeforeHtml:
    if (IsAllWhitespace(token.data)) {
      return;
    }
    InsertElement(std::make_unique<dom::Element>("html"));
    mode_ = Mode::kBeforeHead;
    Reprocess(std::move(token));
    return;

  case Mode::kBeforeHead:
    if (IsAllWhitespace(token.data)) {
      return;
    }
    InsertElement(std::make_unique<dom::Element>("head"));
    mode_ = Mode::kInHead;
    Reprocess(std::move(token));
    return;

  case Mode::kInHead:
    if (IsAllWhitespace(token.data)) {
      AppendText(std::move(token.data));
      return;
    }
    PopElement(); // implicit close of head
    mode_ = Mode::kAfterHead;
    Reprocess(std::move(token));
    return;

  case Mode::kAfterHead:
    if (IsAllWhitespace(token.data)) {
      AppendText(std::move(token.data));
      return;
    }
    InsertElement(std::make_unique<dom::Element>("body"));
    mode_ = Mode::kInBody;
    Reprocess(std::move(token));
    return;

  // The "in template" rules process character tokens using the "in body" rules
  // (13.2.6.4.18), so these two modes share this behaviour.
  case Mode::kInTemplate:
  case Mode::kInBody:
    ReconstructActiveFormatting();
    AppendText(std::move(token.data));
    return;

  case Mode::kText:
    AppendText(std::move(token.data));
    return;

  case Mode::kInTable:
    // If the current node is a table/tbody/template/tfoot/thead/tr, the
    // characters are accumulated in "in table text".  Anything else goes
    // through the foster-parenting path (in body rules).
    if (CurrentNode() != nullptr) {
      const std::string_view tag = CurrentNode()->tag_name();
      if (tag == "table" || tag == "tbody" || tag == "template" || tag == "tfoot" ||
          tag == "thead" || tag == "tr") {
        pending_table_chars_.clear();
        original_mode_ = mode_;
        mode_ = Mode::kInTableText;
        Reprocess(std::move(token));
        return;
      }
    }
    foster_parenting_ = true;
    {
      const Mode saved = mode_;
      mode_ = Mode::kInBody;
      ProcessCharacter(std::move(token));
      if (mode_ == Mode::kInBody) {
        mode_ = saved;
      }
    }
    foster_parenting_ = false;
    return;

  case Mode::kInTableText:
    pending_table_chars_.push_back(std::move(token));
    return;

  case Mode::kInCaption:
  case Mode::kInCell:
    ReconstructActiveFormatting();
    AppendText(std::move(token.data));
    return;

  case Mode::kInColumnGroup:
    if (IsAllWhitespace(token.data)) {
      AppendText(std::move(token.data));
      return;
    }
    // Anything else: pop colgroup, switch to "in table", reprocess.
    if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "colgroup") {
      PopElement();
    }
    mode_ = Mode::kInTable;
    Reprocess(std::move(token));
    return;

  case Mode::kInTableBody:
  case Mode::kInRow:
    // Anything else: the "in table" rules for a character token buffer it
    // into pending table characters, preserving the current insertion mode
    // as the original mode (13.2.6.4.10).  The current node is always a
    // table-ish element here (tbody/thead/tfoot/tr), so buffering applies.
    pending_table_chars_.clear();
    original_mode_ = mode_;
    mode_ = Mode::kInTableText;
    Reprocess(std::move(token));
    return;

  case Mode::kInSelect:
  case Mode::kInSelectInTable:
    // Character tokens inside a select are inserted at the current node
    // (13.2.6.4.16 / 13.2.6.4.17).
    AppendText(std::move(token.data));
    return;

  case Mode::kAfterBody:
    if (IsAllWhitespace(token.data)) {
      AppendText(std::move(token.data));
      return;
    }
    mode_ = Mode::kInBody;
    Reprocess(std::move(token));
    return;

  case Mode::kAfterAfterBody:
    if (IsAllWhitespace(token.data)) {
      AppendText(std::move(token.data));
      return;
    }
    mode_ = Mode::kInBody;
    Reprocess(std::move(token));
    return;
  }
}

void Parser::ProcessStartTag(Token token)
{
  switch (mode_) {
  case Mode::kInitial:
    mode_ = Mode::kBeforeHtml;
    Reprocess(std::move(token));
    return;

  case Mode::kBeforeHtml:
    if (token.name == "html") {
      InsertElement(CreateElement(token));
      mode_ = Mode::kBeforeHead;
      return;
    }
    InsertElement(std::make_unique<dom::Element>("html"));
    mode_ = Mode::kBeforeHead;
    Reprocess(std::move(token));
    return;

  case Mode::kBeforeHead:
    if (token.name == "html") {
      mode_ = Mode::kInHead;
      Reprocess(std::move(token));
      return;
    }
    if (token.name == "head") {
      InsertElement(CreateElement(token));
      head_element_ = stack_.back();
      mode_ = Mode::kInHead;
      return;
    }
    InsertElement(std::make_unique<dom::Element>("head"));
    head_element_ = stack_.back();
    mode_ = Mode::kInHead;
    Reprocess(std::move(token));
    return;

  case Mode::kInHead:
    if (token.name == "html") {
      return; // merge attributes is not needed; html already exists
    }
    if (IsVoidElement(token.name) &&
        (token.name == "base" || token.name == "basefont" || token.name == "bgsound" ||
         token.name == "link" || token.name == "meta")) {
      InsertElement(CreateElement(token));
      PopElement();
      return;
    }
    if (token.name == "title" || token.name == "style" || token.name == "script") {
      InsertElement(CreateElement(token));
      mode_before_text_ = Mode::kInHead;
      tokenizer_.StartRawText(token.name);
      mode_ = Mode::kText;
      return;
    }
    if (token.name == "noscript" || token.name == "noframes") {
      // WHATWG 13.2.6.4.4: a <noscript> start tag in head while scripting is
      // ENABLED inserts the element and switches the tokenizer to RAWTEXT.
      // (With scripting *disabled* it would be an ordinary element -- but this
      // engine does run page scripts, so RAWTEXT is both the spec-correct and
      // the safe form: the content stays text instead of becoming live
      // elements, which previously meant real network requests for images and
      // stylesheets that the author had explicitly marked as script-disabled.)
      //
      // Regression: this branch used to only insert the element and return.
      // That left the insertion mode at kInHead with <noscript> on the stack,
      // so the first start tag *inside* <noscript> fell through to the kInHead
      // "anything else" rule, whose PopElement() popped <noscript> instead of
      // <head>.  The stack of open elements and the insertion mode then
      // desynchronised for the rest of the document: the real <body> was
      // inserted as a child of <head>, and every element after it became a
      // direct child of <html>.  `document.body` was consequently null for
      // the whole document.  <noframes> is RAWTEXT per spec unconditionally.
      InsertElement(CreateElement(token));
      mode_before_text_ = Mode::kInHead;
      tokenizer_.StartRawText(token.name);
      mode_ = Mode::kText;
      return;
    }
    if (token.name == "template") {
      // WHATWG 13.2.6.4.4: a <template> start tag inserts the element, pushes
      // a marker, sets the insertion mode to "in template" and pushes it onto
      // the stack of template insertion modes.  Its content becomes a child of
      // the template contents fragment (13.2.5.3), not of the element.
      OpenTemplate(std::move(token));
      return;
    }
    if (token.name == "head") {
      return;
    }
    PopElement(); // implicit close of head
    mode_ = Mode::kAfterHead;
    Reprocess(std::move(token));
    return;

  case Mode::kAfterHead:
    if (token.name == "html") {
      mode_ = Mode::kInBody;
      Reprocess(std::move(token));
      return;
    }
    if (token.name == "body") {
      InsertElement(CreateElement(token));
      mode_ = Mode::kInBody;
      return;
    }
    // base, basefont, bgsound, link, meta, noframes, script, style,
    // template, title: push the head element pointer, process with the
    // "in head" rules, then remove the head element again (13.2.6.4.6).
    if (token.name == "base" || token.name == "basefont" || token.name == "bgsound" ||
        token.name == "link" || token.name == "meta" || token.name == "noframes" ||
        token.name == "script" || token.name == "style" || token.name == "template" ||
        token.name == "title") {
      if (head_element_ != nullptr) {
        stack_.push_back(head_element_);
        ProcessInHead(std::move(token));
        for (auto it = stack_.begin(); it != stack_.end(); ++it) {
          if (*it == head_element_) {
            stack_.erase(it);
            break;
          }
        }
        return;
      }
    }
    InsertElement(std::make_unique<dom::Element>("body"));
    mode_ = Mode::kInBody;
    Reprocess(std::move(token));
    return;

  case Mode::kInBody: {
    const std::string& tag = token.name;

    if (tag == "html") {
      return; // attributes of the document element are already set
    }
    if (tag == "head") {
      return; // parse error; ignored
    }
    if (IsIgnoredInBodyStartTag(tag)) {
      // WHATWG 13.2.6.4.7: caption/col/colgroup/frame/head/tbody/td/tfoot/
      // th/thead/tr start tags are parse errors in the "in body" mode and are
      // ignored.  This is what makes div.innerHTML = "<td>x" drop the stray
      // cell instead of creating one.
      return;
    }
    if (tag == "body") {
      // WHATWG 13.2.6.4.7: a second <body> start tag is a parse error; its
      // attributes are copied onto the existing body if they are not already
      // present.  Needed when an earlier in-head "anything else" token
      // implied a body (and for sites that emit two body tags).
      if (dom::Element* body = FindInStack("body")) {
        for (const Attribute& attr : token.attributes) {
          if (!body->HasAttribute(attr.name)) {
            body->SetAttribute(attr.name, attr.value);
          }
        }
      }
      return;
    }
    if (tag == "template") {
      // WHATWG 13.2.6.4.7: a <template> start tag is processed using the rules
      // for the "in head" insertion mode (which open the template and switch to
      // "in template").
      ProcessInHead(std::move(token));
      return;
    }
    if (tag == "form") {
      // WHATWG 13.2.6.4.7 "form element pointer" (13.2.1).  A second <form>
      // whose form element pointer is already set, with no template element on
      // the stack, is a parse error and is ignored; otherwise any open form in
      // scope is a parse error and is removed from the stack of open elements.
      // The pointer is only set when there is no template element on the stack,
      // so a <form> inside <template> does not capture form ownership.
      if (form_element_ != nullptr && !StackHasTemplate()) {
        return; // parse error; ignore
      }
      if (dom::Element* existing = FindInScopeElement("form")) {
        auto it = std::find(stack_.begin(), stack_.end(), existing);
        if (it != stack_.end()) {
          stack_.erase(it);
        }
      }
      dom::Element* form = InsertElement(CreateElement(token));
      if (form != nullptr && !StackHasTemplate()) {
        form_element_ = form;
      }
      return;
    }
    if (tag == "image") {
      // "image" is a parse error; treat as "img" (13.2.6.4.7).
      token.name = "img";
      ProcessStartTag(std::move(token));
      return;
    }
    if (IsVoidElement(tag)) {
      if (tag == "hr") {
        ClosePElement();
      }
      InsertElement(CreateElement(token));
      PopElement();
      return;
    }
    if (tag == "title" || tag == "style" || tag == "script" || tag == "textarea" ||
        IsRawTextElement(tag)) {
      InsertElement(CreateElement(token));
      mode_before_text_ = Mode::kInBody;
      tokenizer_.StartRawText(tag);
      mode_ = Mode::kText;
      return;
    }
    if (tag == "plaintext") {
      ClosePElement();
      InsertElement(CreateElement(token));
      tokenizer_.StartPlaintext();
      return;
    }
    if (tag == "p") {
      ClosePElement();
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "li") {
      // WHATWG 13.2.6.4.7: walk the stack toward the root, looking for an
      // open li element, but stop at the first special element that is not
      // address, div or p (a nested <ul>/<ol> is special, so a <li> inside
      // one does not close an outer list item).
      bool done = false;
      for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
        const std::string_view t = (*it)->tag_name();
        if (t == "li") {
          GenerateImpliedEndTags("li");
          PopThrough("li");
          done = true;
          break;
        }
        if (IsSpecialElement(t) && t != "address" && t != "div" && t != "p") {
          done = true;
          break;
        }
      }
      (void)done;
      ClosePElement();
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "dd" || tag == "dt") {
      // A dd/dt start tag closes an open dd or dt (13.2.6.4.7).
      if (InScope("dd")) {
        GenerateImpliedEndTags("dd");
        PopThrough("dd");
      }
      if (InScope("dt")) {
        GenerateImpliedEndTags("dt");
        PopThrough("dt");
      }
      ClosePElement();
      InsertElement(CreateElement(token));
      return;
    }
    if (IsHeadingTag(tag)) {
      // Close an open heading if one exists.
      for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
        if (IsHeadingTag((*it)->tag_name())) {
          // Pop through the found heading.
          while (!stack_.empty()) {
            dom::Element* e = stack_.back();
            PopElement();
            if (IsHeadingTag(e->tag_name())) {
              break;
            }
          }
          break;
        }
      }
      ClosePElement();
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "table") {
      ClosePElement();
      InsertElement(CreateElement(token));
      mode_ = Mode::kInTable;
      return;
    }
    if (IsBlockElement(tag) || tag == "center") {
      ClosePElement();
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "button") {
      if (InScope("button")) {
        GenerateImpliedEndTags();
        PopThrough("button");
      }
      ReconstructActiveFormatting();
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "a") {
      ReconstructActiveFormatting();
      if (FindInStack("a") != nullptr) {
        PopThrough("a");
      }
      InsertElement(CreateElement(token));
      PushActiveFormatting(stack_.back());
      return;
    }
    if (tag == "option") {
      // An open option is closed by the next option (13.2.6.4.7).
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "option") {
        PopElement();
      }
      ReconstructActiveFormatting();
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "optgroup") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "option") {
        PopElement();
      }
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "optgroup") {
        PopElement();
      }
      ReconstructActiveFormatting();
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "select") {
      ReconstructActiveFormatting();
      InsertElement(CreateElement(token));
      // The surrounding context selects the select insertion mode
      // (13.2.6.4.7): inside a table section or cell the table-aware variant
      // applies, so table tags can still break out of the select.  The
      // context is read from the open elements (the select is current);
      // mode_ itself may be a temporary "in body" during delegation.
      bool table_context = false;
      for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
        const std::string_view t = (*it)->tag_name();
        if (t == "select") {
          continue;
        }
        table_context = t == "td" || t == "th" || t == "tr" || t == "tbody" || t == "thead" ||
                        t == "tfoot" || t == "caption" || t == "table";
        break;
      }
      mode_ = table_context ? Mode::kInSelectInTable : Mode::kInSelect;
      return;
    }

    if (tag == "math") {
      // WHATWG 13.2.6.4.7: a <math> start tag creates a MathML element and
      // the foreign content rules take over for its content (the tree
      // construction dispatcher, 13.2.6).
      ReconstructActiveFormatting();
      AdjustMathMlAttributes(token);
      InsertElement(CreateElement(token, kMathMlNamespace));
      if (token.self_closing) {
        PopElement();
      }
      return;
    }
    if (tag == "svg") {
      // WHATWG 13.2.6.4.7: likewise for <svg>, in the SVG namespace.
      ReconstructActiveFormatting();
      AdjustSvgAttributes(token);
      InsertElement(CreateElement(token, kSvgNamespace));
      if (token.self_closing) {
        PopElement();
      }
      return;
    }

    // Any other start tag: inline element or unknown element.
    if (IsFormattingElement(tag)) {
      ReconstructActiveFormatting();
    }
    InsertElement(CreateElement(token));
    if (IsFormattingElement(tag)) {
      PushActiveFormatting(stack_.back());
    }
    // The self-closing flag on a non-void HTML element is a parse error and
    // is ignored (13.2.6.4.7 "non-void-html-element-start-tag-with-
    // trailing-solidus"); foreign content is not produced here.
    return;
  }

  case Mode::kText:
    // Character data should have arrived as kCharacter; a stray start tag
    // is dropped.
    return;

  case Mode::kInTable:
    ProcessStartTagInTable(std::move(token));
    return;

  case Mode::kInTableText:
    // Character tokens are buffered; a start tag is processed as
    // "anything else" (flushed by ProcessToken) — the token reaches here
    // only after the pending characters have been handled.
    ProcessStartTagInTable(std::move(token));
    return;

  case Mode::kInCaption:
    if (IsTableCaptionColumn(token.name)) {
      // Start tag whose name is one of: caption, col, colgroup, tbody, td,
      // tfoot, th, thead, tr.
      if (!InTableScope("caption")) {
        return; // parse error; ignore (fragment case)
      }
      GenerateImpliedEndTags();
      PopThrough("caption");
      ClearActiveFormattingToMarker();
      mode_ = Mode::kInTable;
      Reprocess(std::move(token));
      return;
    }
    // Anything else: in-body rules without changing the insertion mode
    // (13.2.6.4.11), so a following </caption> still closes the caption.
    {
      const Mode saved = mode_;
      mode_ = Mode::kInBody;
      ProcessStartTag(std::move(token));
      if (mode_ == Mode::kInBody) {
        mode_ = saved;
      }
    }
    return;

  case Mode::kInColumnGroup:
    if (token.name == "html") {
      mode_ = Mode::kInBody;
      ProcessStartTag(std::move(token));
      return;
    }
    if (token.name == "col") {
      InsertElement(CreateElement(token));
      PopElement();
      return;
    }
    if (token.name == "template") {
      ProcessInHead(std::move(token));
      return;
    }
    // Anything else.
    if (CurrentNode() != nullptr && CurrentNode()->tag_name() != "colgroup") {
      return; // parse error; ignore
    }
    PopElement();
    mode_ = Mode::kInTable;
    Reprocess(std::move(token));
    return;

  case Mode::kInTableBody:
    if (token.name == "tr") {
      ClearStackBackToTableBodyContext();
      InsertElement(CreateElement(token));
      mode_ = Mode::kInRow;
      return;
    }
    if (token.name == "th" || token.name == "td") {
      ClearStackBackToTableBodyContext();
      InsertElement(std::make_unique<dom::Element>("tr"));
      mode_ = Mode::kInRow;
      Reprocess(std::move(token));
      return;
    }
    if (token.name == "caption" || token.name == "col" || token.name == "colgroup" ||
        token.name == "tbody" || token.name == "tfoot" || token.name == "thead") {
      if (!InTableScope("tbody") && !InTableScope("thead") && !InTableScope("tfoot")) {
        return; // parse error; ignore
      }
      ClearStackBackToTableBodyContext();
      PopElement();
      mode_ = Mode::kInTable;
      Reprocess(std::move(token));
      return;
    }
    // Anything else.
    mode_ = Mode::kInTable;
    ProcessStartTag(std::move(token));
    return;

  case Mode::kInRow:
    if (token.name == "th" || token.name == "td") {
      ClearStackBackToTableRowContext();
      InsertElement(CreateElement(token));
      mode_ = Mode::kInCell;
      PushFormattingMarker();
      return;
    }
    if (token.name == "caption" || token.name == "col" || token.name == "colgroup" ||
        token.name == "tbody" || token.name == "tfoot" || token.name == "thead" ||
        token.name == "tr") {
      if (!InTableScope("tr")) {
        return; // parse error; ignore
      }
      ClearStackBackToTableRowContext();
      PopElement();
      mode_ = Mode::kInTableBody;
      Reprocess(std::move(token));
      return;
    }
    // Anything else.
    mode_ = Mode::kInTable;
    ProcessStartTag(std::move(token));
    return;

  case Mode::kInCell:
    if (IsTableCaptionColumn(token.name)) {
      if (!InTableScope("td") && !InTableScope("th")) {
        return; // parse error; ignore
      }
      CloseTableCell();
      Reprocess(std::move(token));
      return;
    }
    // Anything else: process with the "in body" rules without changing the
    // insertion mode (13.2.6.4.15).  Leaving mode_ at kInBody would make a
    // following </td> take the in-body path (PopThrough) instead of closing
    // the cell, leaking active formatting elements past the table.
    ProcessWithInBodyRules(std::move(token));
    return;

  case Mode::kInSelect:
    ProcessInSelect(std::move(token));
    return;

  case Mode::kInSelectInTable:
    ProcessInSelectInTable(std::move(token));
    return;

  case Mode::kInTemplate:
    ProcessInTemplate(std::move(token));
    return;

  case Mode::kAfterBody:
    if (token.name == "html") {
      mode_ = Mode::kInBody;
      Reprocess(std::move(token));
      return;
    }
    mode_ = Mode::kInBody;
    Reprocess(std::move(token));
    return;

  case Mode::kAfterAfterBody:
    if (token.name == "html") {
      mode_ = Mode::kInBody;
      Reprocess(std::move(token));
      return;
    }
    mode_ = Mode::kInBody;
    Reprocess(std::move(token));
    return;
  }
}

void Parser::ProcessEndTag(Token token)
{
  switch (mode_) {
  case Mode::kInitial:
  case Mode::kBeforeHtml:
    return; // parse error; ignored

  case Mode::kBeforeHead:
    // An end tag here is a parse error; ignore it rather than popping the
    // html root (head has not been inserted yet).
    return;

  case Mode::kInHead:
    if (token.name == "head") {
      PopElement();
      mode_ = Mode::kAfterHead;
      return;
    }
    if (token.name == "template") {
      // WHATWG 13.2.6.4.4: the </template> rules (pop back to the template,
      // clear active formatting to the marker, pop the template insertion mode,
      // reset the insertion mode).  Reached from in body, in table, in table
      // body, in row, in column group and in template via the delegation to
      // the in head rules.
      CloseTemplate();
      return;
    }
    if (token.name == "noscript" || token.name == "noframes") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == token.name) {
        PopElement();
      }
      return;
    }
    if (token.name == "html" || token.name == "body") {
      PopElement();
      mode_ = Mode::kAfterHead;
      Reprocess(std::move(token));
      return;
    }
    PopElement(); // implicit close of head
    mode_ = Mode::kAfterHead;
    Reprocess(std::move(token));
    return;

  case Mode::kAfterHead:
    return; // parse error; ignored

  case Mode::kInBody: {
    const std::string& tag = token.name;
    if (tag == "body") {
      if (InScope("body")) {
        mode_ = Mode::kAfterBody;
      }
      return;
    }
    if (tag == "html") {
      // WHATWG 13.2.6.4.7: if the stack of open elements has no body element in
      // scope, </html> is a parse error and must be ignored.  This is the
      // fragment case (the synthetic root has no body); ignoring it keeps
      // trailing comments/text out of the synthetic root and inside the
      // fragment.
      if (!InScope("body")) {
        return;
      }
      mode_ = Mode::kAfterBody;
      Reprocess(std::move(token));
      return;
    }
    if (tag == "form") {
      // WHATWG 13.2.6.4.7 </form>.  Without a template on the stack the target
      // is the form element pointer, which is cleared even when the token is
      // then ignored.  With a template on the stack the nearest form in scope
      // is removed instead and the pointer is left untouched.
      if (!StackHasTemplate()) {
        dom::Element* node = form_element_;
        form_element_ = nullptr;
        if (node == nullptr || !ElementInScope(node)) {
          return; // parse error; ignore
        }
        GenerateImpliedEndTags();
        // "If the current node is not node, then this is a parse error" -- no
        // action beyond the diagnostic.
        auto it = std::find(stack_.begin(), stack_.end(), node);
        if (it != stack_.end()) {
          stack_.erase(it);
        }
        return;
      }
      dom::Element* node = FindInScopeElement("form");
      if (node == nullptr) {
        return; // parse error; ignore
      }
      GenerateImpliedEndTags();
      auto it = std::find(stack_.begin(), stack_.end(), node);
      if (it != stack_.end()) {
        stack_.erase(it);
      }
      return;
    }
    if (tag == "template") {
      // WHATWG 13.2.6.4.7: an end tag whose tag name is "template" is processed
      // using the rules for the "in head" insertion mode.  CloseTemplate is
      // called directly rather than through ProcessInHead: the wrapper would
      // mistake the kInHead mode that ResetInsertionMode legitimately selects
      // (a still-open <head>) for "unchanged" and restore the delegating mode.
      CloseTemplate();
      return;
    }
    if (tag == "br") {
      // WHATWG: </br> is treated as a <br> start tag.
      Reprocess(Token::MakeStartTag("br", {}, /*self_closing=*/false));
      return;
    }
    if (tag == "p") {
      if (InScope("p")) {
        PopThrough("p");
      }
      return;
    }
    if (tag == "li") {
      if (InListItemScope("li")) {
        GenerateImpliedEndTags("li");
        PopThrough("li");
      }
      return;
    }
    if (IsHeadingTag(tag)) {
      for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
        if (IsHeadingTag((*it)->tag_name())) {
          while (!stack_.empty()) {
            dom::Element* e = stack_.back();
            PopElement();
            if (IsHeadingTag(e->tag_name())) {
              break;
            }
          }
          return;
        }
      }
      return;
    }
    if (IsFormattingElement(tag)) {
      RunAdoptionAgency(tag);
      return;
    }
    if (InScope(tag)) {
      PopThrough(tag);
    }
    return;
  }

  case Mode::kText:
    // The matching end tag of a raw text element.
    PopElement();
    mode_ = mode_before_text_;
    return;

  case Mode::kInTable:
    ProcessEndTagInTable(std::move(token));
    return;

  case Mode::kInTableText:
    ProcessEndTagInTable(std::move(token));
    return;

  case Mode::kInCaption: {
    const std::string& tag = token.name;
    if (tag == "caption") {
      if (!InTableScope("caption")) {
        return; // parse error; ignore
      }
      GenerateImpliedEndTags();
      PopThrough("caption");
      ClearActiveFormattingToMarker();
      mode_ = Mode::kInTable;
      return;
    }
    if (tag == "table") {
      if (!InTableScope("caption")) {
        return; // parse error; ignore
      }
      GenerateImpliedEndTags();
      PopThrough("caption");
      ClearActiveFormattingToMarker();
      mode_ = Mode::kInTable;
      Reprocess(std::move(token));
      return;
    }
    if (tag == "body" || tag == "col" || tag == "colgroup" || tag == "html" || tag == "tbody" ||
        tag == "td" || tag == "tfoot" || tag == "th" || tag == "thead" || tag == "tr") {
      return; // parse error; ignore
    }
    // Anything else: in-body rules without changing the insertion mode.
    {
      const Mode saved = mode_;
      mode_ = Mode::kInBody;
      ProcessEndTag(std::move(token));
      if (mode_ == Mode::kInBody) {
        mode_ = saved;
      }
    }
    return;
  }

  case Mode::kInColumnGroup:
    if (token.name == "colgroup") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() != "colgroup") {
        return; // parse error; ignore
      }
      PopElement();
      mode_ = Mode::kInTable;
      return;
    }
    if (token.name == "col") {
      return; // parse error; ignore
    }
    if (token.name == "template") {
      CloseTemplate();
      return;
    }
    // Anything else.
    if (CurrentNode() != nullptr && CurrentNode()->tag_name() != "colgroup") {
      return; // parse error; ignore
    }
    PopElement();
    mode_ = Mode::kInTable;
    Reprocess(std::move(token));
    return;

  case Mode::kInTableBody: {
    const std::string& tag = token.name;
    if (tag == "tbody" || tag == "tfoot" || tag == "thead") {
      if (!InTableScope(tag)) {
        return; // parse error; ignore
      }
      ClearStackBackToTableBodyContext();
      PopElement();
      mode_ = Mode::kInTable;
      return;
    }
    if (tag == "table") {
      if (!InTableScope("tbody") && !InTableScope("thead") && !InTableScope("tfoot")) {
        return; // parse error; ignore
      }
      ClearStackBackToTableBodyContext();
      PopElement();
      mode_ = Mode::kInTable;
      Reprocess(std::move(token));
      return;
    }
    if (tag == "body" || tag == "caption" || tag == "col" || tag == "colgroup" || tag == "html" ||
        tag == "td" || tag == "th" || tag == "tr") {
      return; // parse error; ignore
    }
    mode_ = Mode::kInTable;
    ProcessEndTag(std::move(token));
    return;
  }

  case Mode::kInRow: {
    const std::string& tag = token.name;
    if (tag == "tr") {
      if (!InTableScope("tr")) {
        return; // parse error; ignore
      }
      ClearStackBackToTableRowContext();
      PopElement();
      mode_ = Mode::kInTableBody;
      return;
    }
    if (tag == "table") {
      if (!InTableScope("tr")) {
        return; // parse error; ignore
      }
      ClearStackBackToTableRowContext();
      PopElement();
      mode_ = Mode::kInTableBody;
      Reprocess(std::move(token));
      return;
    }
    if (tag == "tbody" || tag == "tfoot" || tag == "thead") {
      if (!InTableScope(tag)) {
        return; // parse error; ignore
      }
      if (!InTableScope("tr")) {
        return; // parse error; ignore
      }
      ClearStackBackToTableRowContext();
      PopElement();
      mode_ = Mode::kInTableBody;
      Reprocess(std::move(token));
      return;
    }
    if (tag == "body" || tag == "caption" || tag == "col" || tag == "colgroup" || tag == "html" ||
        tag == "td" || tag == "th") {
      return; // parse error; ignore
    }
    mode_ = Mode::kInTable;
    ProcessEndTag(std::move(token));
    return;
  }

  case Mode::kInCell: {
    const std::string& tag = token.name;
    if (tag == "td" || tag == "th") {
      if (!InTableScope(tag)) {
        return; // parse error; ignore
      }
      GenerateImpliedEndTags();
      while (!stack_.empty()) {
        const std::string_view t = stack_.back()->tag_name();
        PopElement();
        if (t == "td" || t == "th") {
          break;
        }
      }
      ClearActiveFormattingToMarker();
      mode_ = Mode::kInRow;
      return;
    }
    if (tag == "table" || tag == "tbody" || tag == "tfoot" || tag == "thead" || tag == "tr") {
      if (!InTableScope(tag)) {
        return; // parse error; ignore
      }
      CloseTableCell();
      Reprocess(std::move(token));
      return;
    }
    if (tag == "body" || tag == "caption" || tag == "col" || tag == "colgroup" || tag == "html") {
      return; // parse error; ignore
    }
    // Anything else: in-body rules without changing the insertion mode
    // (13.2.6.4.15), so a following </td> still closes the cell.
    ProcessWithInBodyRules(std::move(token));
    return;
  }

  case Mode::kInSelect:
    ProcessInSelect(std::move(token));
    return;

  case Mode::kInSelectInTable:
    ProcessInSelectInTable(std::move(token));
    return;

  case Mode::kInTemplate:
    ProcessInTemplate(std::move(token));
    return;

  case Mode::kAfterBody:
    if (token.name == "html") {
      mode_ = Mode::kAfterAfterBody;
      return;
    }
    mode_ = Mode::kInBody;
    Reprocess(std::move(token));
    return;

  case Mode::kAfterAfterBody:
    return; // parse error; ignored
  }
}

// The rules for the "in table" insertion mode (13.2.6.4.9), start tags.
void Parser::ProcessStartTagInTable(Token token)
{
  const std::string& tag = token.name;
  if (tag == "caption") {
    ClearStackBackToTableContext();
    PushFormattingMarker();
    InsertElement(CreateElement(token));
    mode_ = Mode::kInCaption;
    return;
  }
  if (tag == "colgroup") {
    ClearStackBackToTableContext();
    InsertElement(CreateElement(token));
    mode_ = Mode::kInColumnGroup;
    return;
  }
  if (tag == "col") {
    ClearStackBackToTableContext();
    InsertElement(std::make_unique<dom::Element>("colgroup"));
    mode_ = Mode::kInColumnGroup;
    Reprocess(std::move(token));
    return;
  }
  if (tag == "tbody" || tag == "tfoot" || tag == "thead") {
    ClearStackBackToTableContext();
    InsertElement(CreateElement(token));
    mode_ = Mode::kInTableBody;
    return;
  }
  if (tag == "td" || tag == "th" || tag == "tr") {
    ClearStackBackToTableContext();
    InsertElement(std::make_unique<dom::Element>("tbody"));
    mode_ = Mode::kInTableBody;
    Reprocess(std::move(token));
    return;
  }
  if (tag == "table") {
    if (!InTableScope("table")) {
      return; // parse error; ignore
    }
    PopThrough("table");
    ResetInsertionMode();
    Reprocess(std::move(token));
    return;
  }
  if (tag == "style" || tag == "script" || tag == "template") {
    // "Process the token using the rules for the in head insertion mode"
    // (13.2.6.4.9).  ProcessInHead records the delegating mode ("in table") as
    // the raw text element's original insertion mode, so </style>/</script>
    // returns here rather than to "in head".
    ProcessInHead(std::move(token));
    return;
  }
  if (tag == "input") {
    // A hidden input is inserted and immediately popped; anything else is
    // handled by foster parenting (below).
    for (const Attribute& attr : token.attributes) {
      if (attr.name == "type" && base::ToLower(attr.value) == "hidden") {
        InsertElement(CreateElement(token));
        PopElement();
        return;
      }
    }
    foster_parenting_ = true;
    {
      const Mode saved = mode_;
      mode_ = Mode::kInBody;
      ProcessStartTag(std::move(token));
      if (mode_ == Mode::kInBody) {
        mode_ = saved;
      }
    }
    foster_parenting_ = false;
    return;
  }
  // Anything else: enable foster parenting, process in body, then disable it
  // (13.2.6.4.9), leaving the insertion mode unchanged.
  foster_parenting_ = true;
  {
    const Mode saved = mode_;
    mode_ = Mode::kInBody;
    ProcessStartTag(std::move(token));
    if (mode_ == Mode::kInBody) {
      mode_ = saved;
    }
  }
  foster_parenting_ = false;
}

// The rules for the "in table" insertion mode (13.2.6.4.9), end tags.
void Parser::ProcessEndTagInTable(Token token)
{
  const std::string& tag = token.name;
  if (tag == "table") {
    if (!InTableScope("table")) {
      return; // parse error; ignore
    }
    PopThrough("table");
    ResetInsertionMode();
    return;
  }
  if (tag == "body" || tag == "caption" || tag == "col" || tag == "colgroup" || tag == "html" ||
      tag == "tbody" || tag == "td" || tag == "tfoot" || tag == "th" || tag == "thead" ||
      tag == "tr") {
    return; // parse error; ignore
  }
  if (tag == "template") {
    // In head rules for </template>; called directly so ResetInsertionMode's
    // result is not overwritten by ProcessInHead's "unchanged" restore.
    CloseTemplate();
    return;
  }
  // Anything else.
  foster_parenting_ = true;
  {
    const Mode saved = mode_;
    mode_ = Mode::kInBody;
    ProcessEndTag(std::move(token));
    if (mode_ == Mode::kInBody) {
      mode_ = saved;
    }
  }
  foster_parenting_ = false;
}

// Processes a token with the rules for the "in head" insertion mode
// (13.2.6.4.4).  Used by the "after head" rules for base/link/meta/script/
// style/title etc., where the head element pointer is pushed onto the stack
// first.  If the in-head rules did not change the insertion mode (e.g. a
// void head element), the mode reverts to "after head".
// Runs |token| with the "in body" rules from another insertion mode, restoring
// the mode unless the rules changed it themselves (e.g. textarea switches to
// the text mode).  This mirrors ProcessInHead's wrapper and is the documented
// WHATWG pattern for "process the token using the rules for the in body
// insertion mode".
void Parser::ProcessWithInBodyRules(Token token)
{
  const Mode saved = mode_;
  mode_ = Mode::kInBody;
  ProcessToken(std::move(token));
  if (mode_ == Mode::kInBody) {
    mode_ = saved;
  }
}

// "in template" (WHATWG 13.2.6.4.18).  This mode exists while a template
// element is open.  Content is routed to the mode its token implies, and the
// chosen mode is recorded in template_modes_ so the rules can be resumed after
// nested content (in particular so ResetInsertionMode reaches the right mode).
void Parser::ProcessInTemplate(Token token)
{
  switch (token.type) {
  case TokenType::kCharacter:
  case TokenType::kComment:
  case TokenType::kDoctype:
    // "Process the token using the rules for the in body insertion mode."
    ProcessWithInBodyRules(std::move(token));
    return;

  case TokenType::kStartTag: {
    const std::string& tag = token.name;
    if (tag == "base" || tag == "basefont" || tag == "bgsound" || tag == "link" || tag == "meta" ||
        tag == "noframes" || tag == "script" || tag == "style" || tag == "template" ||
        tag == "title") {
      ProcessInHead(std::move(token));
      return;
    }
    // Pop the current template insertion mode and replace it with the mode that
    // owns this tag, then switch to it and reprocess.
    Mode target = Mode::kInBody;
    if (tag == "caption" || tag == "colgroup" || tag == "tbody" || tag == "tfoot" ||
        tag == "thead") {
      target = Mode::kInTable;
    } else if (tag == "col") {
      target = Mode::kInColumnGroup;
    } else if (tag == "tr") {
      target = Mode::kInTableBody;
    } else if (tag == "td" || tag == "th") {
      target = Mode::kInRow;
    }
    if (!template_modes_.empty()) {
      template_modes_.pop_back();
    }
    template_modes_.push_back(target);
    mode_ = target;
    Reprocess(std::move(token));
    return;
  }

  case TokenType::kEndTag:
    if (token.name == "template") {
      CloseTemplate(); // the in head </template> rules
      return;
    }
    return; // any other end tag is a parse error; ignored

  case TokenType::kEOF:
    return; // EOF is handled by Parse()'s EOF loop (13.2.6.4.18)
  }
}

// "in select" (WHATWG 13.2.6.4.16): only option/optgroup/hr/select/
// input/keygen/textarea/script/template are meaningful; everything else is
// ignored (characters are inserted).
void Parser::ProcessInSelect(Token token)
{
  switch (token.type) {
  case TokenType::kCharacter:
    AppendText(std::move(token.data));
    return;
  case TokenType::kComment:
    AppendNode(std::make_unique<dom::Comment>(token.data));
    return;
  case TokenType::kDoctype:
  case TokenType::kEOF:
    return; // parse error / end of input; ignored here
  case TokenType::kStartTag: {
    const std::string& tag = token.name;
    if (tag == "html") {
      ProcessWithInBodyRules(std::move(token));
      return;
    }
    if (tag == "option") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "option") {
        PopElement();
      }
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "optgroup") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "option") {
        PopElement();
      }
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "optgroup") {
        PopElement();
      }
      InsertElement(CreateElement(token));
      return;
    }
    if (tag == "hr") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "option") {
        PopElement();
      }
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "optgroup") {
        PopElement();
      }
      InsertElement(CreateElement(token));
      PopElement(); // hr is void
      return;
    }
    if (tag == "select") {
      // A nested select is a parse error: close the open one, then reprocess
      // (which starts a new sibling select via the in-body rules).
      if (!InScope("select")) {
        return; // fragment case
      }
      PopThrough("select");
      ResetInsertionMode();
      Reprocess(std::move(token));
      return;
    }
    if (tag == "input" || tag == "keygen" || tag == "textarea") {
      // These close the select and are reprocessed in the surrounding
      // context (a text field after the select, matching browsers).
      if (!InScope("select")) {
        return; // fragment case
      }
      PopThrough("select");
      ResetInsertionMode();
      ProcessWithInBodyRules(std::move(token));
      return;
    }
    if (tag == "script" || tag == "template") {
      ProcessInHead(std::move(token));
      return;
    }
    return; // anything else: parse error; ignored
  }
  case TokenType::kEndTag: {
    const std::string& tag = token.name;
    if (tag == "optgroup") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "option" && stack_.size() >= 2 &&
          stack_[stack_.size() - 2]->tag_name() == "optgroup") {
        PopElement();
      }
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "optgroup") {
        PopElement();
      }
      return;
    }
    if (tag == "option") {
      if (CurrentNode() != nullptr && CurrentNode()->tag_name() == "option") {
        PopElement();
      }
      return;
    }
    if (tag == "select") {
      // Select scope equals the default scope here: optgroup and option are
      // not scope boundaries (13.2.6.1), so InScope is the correct predicate.
      if (!InScope("select")) {
        return; // parse error (fragment case); ignored
      }
      PopThrough("select");
      ResetInsertionMode();
      return;
    }
    if (tag == "template") {
      // In head </template> rules.  Direct call: ProcessInHead would restore the
      // delegating mode if ResetInsertionMode picked "in head".
      CloseTemplate();
      return;
    }
    return; // anything else: parse error; ignored
  }
  }
}

// "in select in table" (WHATWG 13.2.6.4.17): table tags break out of the
// select; everything else follows the in-select rules.
void Parser::ProcessInSelectInTable(Token token)
{
  if (token.type == TokenType::kStartTag || token.type == TokenType::kEndTag) {
    const std::string& tag = token.name;
    const bool table_tag = tag == "caption" || tag == "table" || tag == "tbody" || tag == "tfoot" ||
                           tag == "thead" || tag == "tr" || tag == "td" || tag == "th";
    if (table_tag) {
      if (token.type == TokenType::kEndTag && !InTableScope(tag)) {
        return; // parse error; ignored
      }
      if (!InScope("select")) {
        return; // defensive: malformed stack (fragment case)
      }
      PopThrough("select");
      ResetInsertionMode();
      Reprocess(std::move(token));
      return;
    }
  }
  ProcessInSelect(std::move(token));
}

void Parser::ProcessInHead(Token token)
{
  const Mode saved_mode = mode_;
  mode_ = Mode::kInHead;
  switch (token.type) {
  case TokenType::kStartTag:
    ProcessStartTag(std::move(token));
    break;
  case TokenType::kEndTag:
    ProcessEndTag(std::move(token));
    break;
  case TokenType::kComment:
    ProcessComment(std::move(token));
    break;
  case TokenType::kCharacter:
    ProcessCharacter(std::move(token));
    break;
  case TokenType::kDoctype:
    break; // parse error; ignored
  case TokenType::kEOF:
    break;
  }
  if (mode_ == Mode::kText) {
    // The in head raw text rules recorded "in head" as the original insertion
    // mode.  When this call is a delegation (after head, in table, in column
    // group, in select, in template), the mode active *before* the delegation
    // is the correct original, so </title>, </style>, </script>, </noscript>
    // and </noframes> return there instead of to "in head" (which would leave
    // the parser in the wrong mode after the raw text element).
    mode_before_text_ = saved_mode;
  } else if (mode_ == Mode::kInHead) {
    mode_ = saved_mode;
  }
}

} // namespace neko::html
